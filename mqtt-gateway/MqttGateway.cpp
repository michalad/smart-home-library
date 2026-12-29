#include "MqttGateway.h"

// Domyslne odstepy miedzy probami polaczenia z brokerem. Po kazdej nieudanej
// probie odstep jest podwajany (10 s, 20 s, 40 s, ... az do 5 min), a po
// udanym polaczeniu wraca do minimum.
static const unsigned long DEFAULT_MIN_RECONNECT_MS = 10000;
static const unsigned long DEFAULT_MAX_RECONNECT_MS = 300000;
// Ile maksymalnie czekac na fizyczny link (W5200/W5500) przy starcie.
static const unsigned long LINK_WAIT_MS = 3000;
// Wartosci zgodne z domyslnymi payload_available / payload_not_available w HA.
static const char *AVAILABILITY_ONLINE = "online";
static const char *AVAILABILITY_OFFLINE = "offline";
// Maksymalny czas pomiaru DS18B20 (rozdzielczosc 12 bit = 750 ms) + zapas.
static const unsigned long DS18B20_CONVERSION_MS = 800;
// Ile sekund czekac na odpowiedz brokera (CONNACK). Domyslnie PubSubClient
// czeka 15 s, przez co przyciski nie reagowaly w tym czasie.
static const uint16_t MQTT_SOCKET_TIMEOUT_S = 3;

MqttGateway::MqttGateway(InternetProps internetProps,
                         MqttProps mqttProps,
                         EthernetClient *ethernetClient,
                         PubSubClient *mqttClient,
                         LinkedList<MqttItem> *mqttItems)
{
  Serial.begin(115200);
  this->internetProps = internetProps;
  this->mqttProps = mqttProps;
  this->mqttItems = mqttItems;
  this->ethernetClient = ethernetClient;
  this->mqttClient = mqttClient;
  this->lastRetry = millis();
  this->lastTemperatureRead = millis();
  this->temperatureConversionPending = false;
  this->temperatureConversionStart = 0;
  this->minReconnectDelay = DEFAULT_MIN_RECONNECT_MS;
  this->maxReconnectDelay = DEFAULT_MAX_RECONNECT_MS;
  this->reconnectDelay = DEFAULT_MIN_RECONNECT_MS;
  this->availabilityTopic = mqttProps.deviceName + "/availability";
  this->debouncers = new LinkedList<DebouncerPin>();
  this->tempSensors = new LinkedList<DS18B20Temp>();
}

void MqttGateway::setup()
{
  for (int item = 0; item < mqttItems->size(); item++)
  {
    MqttItem currentItem = mqttItems->get(item);
    if (currentItem.deviceType == ON_OFF)
    {
      initRelay(currentItem.executivePin);
      setupButton(currentItem.inputPin);
    }
    if (currentItem.deviceType == DS18B20)
    {
      DallasTemperature *tempSensor = new DallasTemperature(new OneWire(currentItem.inputPin));
      tempSensor->begin();
      // requestTemperatures() ma tylko zlecic pomiar, wynik odbieramy pozniej.
      tempSensor->setWaitForConversion(false);
      tempSensors->add({tempSensor, -127.0f, currentItem.topicBase});
    }
  }

  mqttClient->setServer(mqttProps.mqttServer, mqttProps.mqttPort);
  mqttClient->setSocketTimeout(MQTT_SOCKET_TIMEOUT_S);

  // Po wlaczeniu zasilania uklad W5x00 bywa gotowy pozniej niz Arduino.
  // Ethernet.begin() w takim wypadku po cichu nic nie robi, dlatego
  // sprawdzamy wynik i ponawiamy inicjalizacje (kolejne proby sa tez w loop()).
  for (int attempt = 0; attempt < 3 && !configureNetwork(); attempt++)
  {
    delay(500);
  }

  // Pierwsze uzgodnienie linku (W5200/W5500) trwa chwile.
  unsigned long start = millis();
  while (Ethernet.linkStatus() == LinkOFF && millis() - start < LINK_WAIT_MS)
  {
    delay(100);
  }

  reconnect();
}

void MqttGateway::setReconnectInterval(unsigned long minMs, unsigned long maxMs)
{
  minReconnectDelay = minMs;
  maxReconnectDelay = maxMs < minMs ? minMs : maxMs;
  reconnectDelay = minReconnectDelay;
}

void MqttGateway::setAvailabilityTopic(String topic)
{
  availabilityTopic = topic;
}

void MqttGateway::loop()
{
  if (mqttClient->connected())
  {
    mqttClient->loop();
  }
  else if (millis() - lastRetry >= reconnectDelay)
  {
    reconnect();
  }
  // Przyciski i czujniki dzialaja niezaleznie od stanu sieci/brokera.
  buttonsLoop();
  ds18b20Loop();
}

boolean MqttGateway::configureNetwork()
{
  Serial.println(F("Initializing Ethernet..."));

  // Bez podanej bramy/maski zachowujemy dotychczasowe domyslne wartosci
  // biblioteki Ethernet (brama x.x.x.1, maska 255.255.255.0).
  if ((uint32_t)internetProps.gateway != 0 && (uint32_t)internetProps.subnet != 0)
  {
    Ethernet.begin(internetProps.mac, internetProps.ip, internetProps.gateway,
                   internetProps.gateway, internetProps.subnet);
  }
  else
  {
    Ethernet.begin(internetProps.mac, internetProps.ip);
  }

  if (!isNetworkConfigured())
  {
    Serial.println(F("Ethernet chip not responding"));
    return false;
  }

  Serial.print(F("Ethernet ready, IP: "));
  Serial.println(Ethernet.localIP());
  return true;
}

boolean MqttGateway::isNetworkConfigured()
{
  // Chip nie wykryty przy starcie albo zgubil konfiguracje (np. po spadku
  // napiecia zresetowal sie sam) - wtedy jego IP nie zgadza sie z naszym.
  return Ethernet.hardwareStatus() != EthernetNoHardware &&
         Ethernet.localIP() == internetProps.ip;
}

void MqttGateway::reconnect()
{
  lastRetry = millis();

  // Zwolnij gniazdo po poprzedniej, nieudanej/zerwanej sesji TCP.
  ethernetClient->stop();

  if (!isNetworkConfigured() && !configureNetwork())
  {
    scheduleNextRetry();
    return;
  }

  // W5100 nie raportuje stanu linku (Unknown), W5200/W5500 tak.
  if (Ethernet.linkStatus() == LinkOFF)
  {
    Serial.println(F("Ethernet cable not connected"));
    scheduleNextRetry();
    return;
  }

  if (!connectToMqtt())
  {
    scheduleNextRetry();
    return;
  }

  reconnectDelay = minReconnectDelay;
  publishAllStates();
  mqttClient->publish(availabilityTopic.c_str(), AVAILABILITY_ONLINE, true);
}

void MqttGateway::scheduleNextRetry()
{
  Serial.print(F("Next MQTT retry in "));
  Serial.print(reconnectDelay / 1000);
  Serial.println(F(" s"));

  unsigned long next = reconnectDelay * 2;
  reconnectDelay = next > maxReconnectDelay ? maxReconnectDelay : next;
}

void MqttGateway::publishAllStates()
{
  // Po (ponownym) polaczeniu wysylamy aktualny stan przekaznikow, bo zmiany
  // zrobione przyciskami bez polaczenia nie dotarly do brokera.
  for (int item = 0; item < mqttItems->size(); item++)
  {
    MqttItem currentItem = mqttItems->get(item);
    if (currentItem.deviceType == ON_OFF && currentItem.executivePin > -1)
    {
      sendOnOff(currentItem.topicBase, digitalRead(currentItem.executivePin));
    }
  }
}

void MqttGateway::initRelay(int executivePin)
{
  if (executivePin > -1)
  {
    digitalWrite(executivePin, mqttProps.relayOff);
    pinMode(executivePin, OUTPUT);
  }
}

void MqttGateway::setupButton(int buttonPin)
{
  if (buttonPin > -1)
  {
    pinMode(buttonPin, INPUT_PULLUP);
    Bounce *debouncer = new Bounce();
    debouncer->attach(buttonPin);
    debouncer->interval(50);
    debouncers->add({buttonPin, debouncer});
  }
}

void MqttGateway::buttonsLoop()
{
  for (int index = 0; index < debouncers->size(); index++)
  {
    DebouncerPin debouncerPin = debouncers->get(index);
    Bounce *debouncer = debouncerPin.debouncer;
    if (debouncer->update())
    {
      int value = debouncer->read();
      if (value == LOW)
      {
        MqttItem assignedItem = findAssignedItem(debouncerPin.pin);
        if (assignedItem.executivePin > -1)
        {
          int newValue = !digitalRead(assignedItem.executivePin);
          digitalWrite(assignedItem.executivePin, newValue);
          sendOnOff(assignedItem.topicBase, newValue);
        }
      }
    }
  }
}

void MqttGateway::ds18b20Loop()
{
  if (tempSensors->size() == 0)
  {
    return;
  }

  // Krok 1: co minute zlec pomiar wszystkim czujnikom naraz (bez czekania).
  if (!temperatureConversionPending)
  {
    if (canReadTemperature())
    {
      for (int index = 0; index < tempSensors->size(); index++)
      {
        tempSensors->get(index).sensor->requestTemperatures();
      }
      temperatureConversionPending = true;
      temperatureConversionStart = millis();
    }
    return;
  }

  // Krok 2: po zakonczeniu konwersji odczytaj wyniki. W miedzyczasie loop()
  // dziala normalnie (MQTT, przyciski), zamiast stac ~750 ms na czujnik.
  if (millis() - temperatureConversionStart < DS18B20_CONVERSION_MS)
  {
    return;
  }

  Serial.println(F("Reading temperature..."));
  for (int index = 0; index < tempSensors->size(); index++)
  {
    DS18B20Temp temperature = tempSensors->get(index);
    float newTemp = temperature.sensor->getTempCByIndex(0);

    int roundedNewTemp = (int)round(newTemp * 10);
    int roundedOldTem = (int)round(temperature.lastTemp * 10);

    if (newTemp > -127 && newTemp < 85 && roundedNewTemp != roundedOldTem)
    {
      Serial.print(F("Updating temperature "));
      Serial.println(newTemp, 1);
      temperature.lastTemp = newTemp;
      tempSensors->set(index, temperature);
      sendTemperature(temperature.topicBase, newTemp);
    }
  }

  temperatureConversionPending = false;
  lastTemperatureRead = millis();
}

MqttItem MqttGateway::findAssignedItem(const int buttonPin)
{
  for (int item = 0; item < mqttItems->size(); item++)
  {
    MqttItem currentItem = mqttItems->get(item);
    if (currentItem.inputPin == buttonPin)
    {
      return currentItem;
    }
  }
  return {-1};
}

boolean MqttGateway::connectToMqtt()
{
  Serial.println(F("Connecting to MQTT..."));
  // "Ostatnia wola" (LWT): jesli Arduino zniknie bez rozlaczenia (brak sieci,
  // brak zasilania, zawieszenie), broker sam opublikuje "offline" po uplywie
  // keep-alive (~1,5 x 15 s). Komunikat jest retained, wiec HA zobaczy go
  // takze po wlasnym restarcie.
  if (!mqttClient->connect(mqttProps.deviceName.c_str(), mqttProps.mqttUser, mqttProps.mqttPassword,
                           availabilityTopic.c_str(), 1, true, AVAILABILITY_OFFLINE))
  {
    Serial.print(F("failed with state "));
    Serial.println(mqttClient->state());
    return false;
  }

  for (int item = 0; item < mqttItems->size(); item++)
  {
    MqttItem currentItem = mqttItems->get(item);
    if (currentItem.deviceType == ON_OFF)
    {
      // Temat musi zyc do konca wywolania subscribe().
      String topic = getCmdTopic(currentItem.topicBase);
      if (!mqttClient->subscribe(topic.c_str()))
      {
        Serial.print(F("Subscribe failed: "));
        Serial.println(topic);
      }
    }
  }
  Serial.println(F("Connected"));
  return true;
}

void MqttGateway::sendOnOff(String topicBase, int currentState)
{
  String topic = getStateTopic(topicBase);
  mqttClient->publish(topic.c_str(), toPayload(currentState), true);
}

void MqttGateway::sendTemperature(String topicBase, float temperature)
{
  String payload = String("{\"temperature\": ")+ String(temperature)+ String(" }");
  mqttClient->publish(topicBase.c_str(), payload.c_str(), true);
}

const char *MqttGateway::toPayload(const bool currentState)
{
  if (currentState == mqttProps.relayOff)
  {
    return "off";
  }
  return "on";
}

void MqttGateway::callback(char *topic, byte *payload, unsigned int length)
{

  Serial.print("Message arrived in topic: ");
  Serial.println(topic);

  for (int item = 0; item < mqttItems->size(); item++)
  {
    MqttItem currentItem = mqttItems->get(item);
    if (currentItem.deviceType == ON_OFF)
    {
      if (String(topic) == getCmdTopic(currentItem.topicBase))
      {
        handleRelay(currentItem.executivePin, payload, length);
        // Potwierdz faktyczny stan przekaznika. Bez tego po (ponownym) polaczeniu
        // HA widzi stan sprzed wykonania zapamietanej (retained) komendy.
        sendOnOff(currentItem.topicBase, digitalRead(currentItem.executivePin));
        // publish() nadpisuje bufor PubSubClient, w ktorym lezy topic i payload,
        // dlatego nie wolno ich juz dalej uzywac.
        break;
      }
    }
  }
  Serial.println("-----------------------");
}

String MqttGateway::getCmdTopic(String topicBase)
{
  return topicBase + "/cmd";
}

String MqttGateway::getStateTopic(String topicBase)
{
  return topicBase + "/state";
}

void MqttGateway::handleRelay(int executivePin, byte *payload, unsigned int length)
{
  if (length == 3 && !strncmp((char *)payload, "off", length))
  {
    digitalWrite(executivePin, mqttProps.relayOff);
  }
  else if (length == 2 && !strncmp((char *)payload, "on", length))
  {
    digitalWrite(executivePin, mqttProps.relayOn);
  }
}

boolean MqttGateway::canReadTemperature()
{
  return millis() - lastTemperatureRead > 60000;
}