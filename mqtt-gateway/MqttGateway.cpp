#include "MqttGateway.h"

#ifdef __AVR__
#include <avr/wdt.h>
#endif

// Odstep miedzy kolejnymi probami polaczenia z brokerem.
static const unsigned long RECONNECT_INTERVAL_MS = 10000;
// Ile maksymalnie czekac na fizyczny link (W5200/W5500) po inicjalizacji.
static const unsigned long LINK_WAIT_MS = 5000;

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
  this->failedAttempts = 0;
  this->rebootAfterFailedAttempts = 10;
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
      tempSensors->add({tempSensor, -127.0f, currentItem.topicBase});
    }
  }

  mqttClient->setServer(mqttProps.mqttServer, mqttProps.mqttPort);

  // Po wlaczeniu zasilania uklad W5x00 bywa gotowy pozniej niz Arduino.
  // Ethernet.begin() w takim wypadku po cichu nic nie robi, a kazda proba
  // polaczenia z brokerem konczy sie bledem az do resetu. Dlatego sprawdzamy
  // wynik i ponawiamy inicjalizacje.
  for (int attempt = 0; attempt < 5 && !connectToNetwork(); attempt++)
  {
    delay(1000);
  }

  if (!connectToMqtt())
  {
    failedAttempts++;
  }
  lastRetry = millis();
}

void MqttGateway::setRebootAfterFailedAttempts(uint8_t attempts)
{
  rebootAfterFailedAttempts = attempts;
}

void MqttGateway::loop()
{
  if (mqttClient->connected())
  {
    mqttClient->loop();
  }
  else if (canReconnect())
  {
    lastRetry = millis();
    reconnect();
  }
  buttonsLoop();
  ds18b20Loop();
}

boolean MqttGateway::connectToNetwork()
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

  if (Ethernet.hardwareStatus() == EthernetNoHardware)
  {
    Serial.println(F("Ethernet chip not found"));
    return false;
  }

  // W5100 nie raportuje stanu linku (Unknown), W5200/W5500 tak.
  unsigned long start = millis();
  while (Ethernet.linkStatus() == LinkOFF && millis() - start < LINK_WAIT_MS)
  {
    delay(100);
  }
  if (Ethernet.linkStatus() == LinkOFF)
  {
    Serial.println(F("Ethernet cable not connected"));
    return false;
  }

  Serial.print(F("Ethernet ready, IP: "));
  Serial.println(Ethernet.localIP());
  return true;
}

void MqttGateway::reconnect()
{
  Serial.println(F("MQTT not connected, retrying..."));

  // Zwolnij gniazdo po poprzedniej, nieudanej/zerwanej sesji TCP.
  ethernetClient->stop();

  // Jesli uklad Ethernet nie zostal poprawnie zainicjalizowany - sprobuj ponownie.
  if (Ethernet.hardwareStatus() == EthernetNoHardware)
  {
    connectToNetwork();
  }

  if (connectToMqtt())
  {
    failedAttempts = 0;
    return;
  }

  failedAttempts++;
  Serial.print(F("Failed attempts: "));
  Serial.println(failedAttempts);

  if (rebootAfterFailedAttempts > 0 && failedAttempts >= rebootAfterFailedAttempts)
  {
    reboot();
  }
}

void MqttGateway::reboot()
{
#ifdef __AVR__
  Serial.println(F("Too many failed attempts, rebooting..."));
  Serial.flush();
  wdt_enable(WDTO_15MS);
  while (true)
  {
  }
#endif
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
  if (canReadTemperature())
  {
    for (int index = 0; index < tempSensors->size(); index++)
    {
      DS18B20Temp temperature = tempSensors->get(index);
      DallasTemperature *tempSensor = temperature.sensor;

      tempSensor->requestTemperatures();
      Serial.println("Reading temperature...");
      float newTemp = tempSensor->getTempCByIndex(0);

      int roundedNewTemp = (int)round(newTemp * 10);
      int roundedOldTem = (int)round(temperature.lastTemp * 10);

      if (newTemp > -127 && newTemp < 85 && roundedNewTemp != roundedOldTem)
      {
        Serial.println("Updating temperature");
        Serial.println(tempSensor->getTempCByIndex(0), 1);
        temperature.lastTemp = newTemp;
        tempSensors->set(index, temperature);
        sendTemperature(temperature.topicBase, newTemp);
      }

      lastTemperatureRead = millis();
    }
  }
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
  if (!mqttClient->connect(mqttProps.deviceName.c_str(), mqttProps.mqttUser, mqttProps.mqttPassword))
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

boolean MqttGateway::canReconnect()
{
  return millis() - lastRetry > RECONNECT_INTERVAL_MS;
}