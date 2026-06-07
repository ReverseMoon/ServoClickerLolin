/*
 * ServoClicker v3 – Wemos D1 Mini / ESP8266
 *
 * Mejoras implementadas:
 *  - Arquitectura NO bloqueante (sin delay)
 *  - Eliminado uso de String
 *  - Reconexión MQTT no bloqueante
 *  - Validación de parámetros
 *  - Rate limiting comandos MQTT
 *  - Heartbeat automático
 *  - Telemetría avanzada
 *  - LongJump (click sostenido)
 *  - Protección básica del servo
 *  - Mejor tolerancia a fallos
 *
 * Tópicos MQTT:
 *
 * SUB:
 *   roblox/cmd
 *      jump
 *      jump:7
 *      loop:on
 *      loop:off
 *      longjump:on
 *      longjump:off
 *
 *   roblox/config
 *      {"interval":1000,"speed":7}
 *
 * PUB:
 *   roblox/status
 *      online/offline
 *
 *   roblox/telemetry
 *      JSON telemetry
 */

#include <ESP8266WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <Servo.h>
#include <ArduinoJson.h>

//
// ─────────────────────────────────────────────
// CONFIG
// ─────────────────────────────────────────────
//

const char* ssid          = "";
const char* wifiPassword  = "";

const char* mqtt_server   = "";
const int   mqtt_port     = 8883;

const char* mqtt_user     = "";
const char* mqtt_password = "";

//
// ─────────────────────────────────────────────
// MQTT TOPICS
// ─────────────────────────────────────────────
//

const char* TOPIC_CMD       = "roblox/cmd";
const char* TOPIC_CONFIG    = "roblox/config";
const char* TOPIC_STATUS    = "roblox/status";
const char* TOPIC_TELEMETRY = "roblox/telemetry";

//
// ─────────────────────────────────────────────
// SERVO
// ─────────────────────────────────────────────
//

const int SERVO_PIN = D5;

const int POS_UP    = 0;
const int POS_DOWN  = 60;

Servo servo;

//
// ─────────────────────────────────────────────
// ESTADO GENERAL
// ─────────────────────────────────────────────
//

int currentSpeed    = 5;
int currentInterval = 1000;

bool loopActive     = false;

unsigned long jumpCount = 0;

bool servoAttached  = false;
bool servoIsDown    = false;

//
// ─────────────────────────────────────────────
// MAQUINA DE ESTADOS DEL SERVO
// ─────────────────────────────────────────────
//

enum ServoState
{
  SERVO_IDLE,
  SERVO_WAIT_RELEASE,
  SERVO_HOLD
};

ServoState servoState = SERVO_IDLE;

unsigned long servoActionTime    = 0;
unsigned long servoPressDuration = 0;

//
// ─────────────────────────────────────────────
// TIMERS
// ─────────────────────────────────────────────
//

unsigned long lastJumpTime         = 0;
unsigned long lastReconnectAttempt = 0;
unsigned long lastHeartbeat        = 0;
unsigned long lastCommandTime      = 0;

//
// ─────────────────────────────────────────────
// MQTT
// ─────────────────────────────────────────────
//

WiFiClientSecure espClient;
PubSubClient client(espClient);

//
// ─────────────────────────────────────────────
// SERVO HELPERS
// ─────────────────────────────────────────────
//

void attachServo()
{
  if (!servoAttached)
  {
    servo.attach(SERVO_PIN);
    servoAttached = true;
  }
}

void detachServo()
{
  if (servoAttached)
  {
    servo.detach();
    servoAttached = false;
  }
}

//
// ─────────────────────────────────────────────
// SPEED → DELAY
// ─────────────────────────────────────────────
//

int speedToDelay(int speed)
{
  if (speed < 1) speed = 1;
  if (speed > 10) speed = 10;

  return 160 - ((speed - 1) * 13);
}

//
// ─────────────────────────────────────────────
// TELEMETRY
// ─────────────────────────────────────────────
//

void publishTelemetry()
{
  if (!client.connected())
    return;

  StaticJsonDocument<256> doc;

  doc["jumps"]     = jumpCount;
  doc["looping"]   = loopActive;
  doc["interval"]  = currentInterval;
  doc["speed"]     = currentSpeed;
  doc["hold"]      = (servoState == SERVO_HOLD);
  doc["heap"]      = ESP.getFreeHeap();
  doc["wifi"]      = WiFi.RSSI();
  doc["connected"] = client.connected();
  doc["uptime"]    = millis();

  char buffer[256];

  size_t len = serializeJson(doc, buffer);

  bool ok = client.publish(TOPIC_TELEMETRY, buffer, len);

  if (!ok)
  {
    Serial.println("ERROR publish telemetry");
  }
}

//
// ─────────────────────────────────────────────
// SERVO ACTIONS
// ─────────────────────────────────────────────
//

void moveServoDown()
{
  attachServo();

  if (!servoIsDown)
  {
    servo.write(POS_DOWN);
    servoIsDown = true;
  }
}

void moveServoUp()
{
  attachServo();

  if (servoIsDown)
  {
    servo.write(POS_UP);
    servoIsDown = false;
  }
}

//
// ─────────────────────────────────────────────
// START JUMP
// ─────────────────────────────────────────────
//

void startJump(int speed)
{
  if (servoState != SERVO_IDLE)
    return;

  servoPressDuration = speedToDelay(speed);

  moveServoDown();

  servoActionTime = millis();

  servoState = SERVO_WAIT_RELEASE;

  Serial.print("Jump start speed=");
  Serial.println(speed);
}

//
// ─────────────────────────────────────────────
// LONG JUMP
// ─────────────────────────────────────────────
//

void startLongJump()
{
  moveServoDown();

  servoState = SERVO_HOLD;

  Serial.println("LongJump ON");

  publishTelemetry();
}

void stopLongJump()
{
  moveServoUp();

  servoState = SERVO_IDLE;

  Serial.println("LongJump OFF");

  publishTelemetry();

  // Opcional:
  // detachServo();
}

//
// ─────────────────────────────────────────────
// UPDATE SERVO STATE MACHINE
// ─────────────────────────────────────────────
//

void updateServo()
{
  unsigned long now = millis();

  switch (servoState)
  {
    case SERVO_WAIT_RELEASE:

      if (now - servoActionTime >= servoPressDuration)
      {
        moveServoUp();

        servoState = SERVO_IDLE;

        jumpCount++;

        Serial.print("Jump complete #");
        Serial.println(jumpCount);

        publishTelemetry();

        // Opcional:
        // detachServo();
      }

      break;

    case SERVO_HOLD:
      // mantener sostenido
      break;

    case SERVO_IDLE:
    default:
      break;
  }
}

//
// ─────────────────────────────────────────────
// CONFIG JSON
// ─────────────────────────────────────────────
//

void applyConfig(const char* json)
{
  StaticJsonDocument<128> doc;

  DeserializationError err = deserializeJson(doc, json);

  if (err)
  {
    Serial.println("JSON invalido");
    return;
  }

  if (doc.containsKey("interval"))
  {
    int val = doc["interval"];

    if (val >= 50 && val <= 60000)
    {
      currentInterval = val;
    }
  }

  if (doc.containsKey("speed"))
  {
    int val = doc["speed"];

    if (val >= 1 && val <= 10)
    {
      currentSpeed = val;
    }
  }

  Serial.print("Config aplicada interval=");
  Serial.print(currentInterval);

  Serial.print(" speed=");
  Serial.println(currentSpeed);

  publishTelemetry();
}

//
// ─────────────────────────────────────────────
// MQTT CALLBACK
// ─────────────────────────────────────────────
//

void callback(char* topic, byte* payload, unsigned int length)
{
  //
  // RATE LIMIT
  //

  if (millis() - lastCommandTime < 50)
    return;

  lastCommandTime = millis();

  //
  // COPY PAYLOAD SAFE
  //

  char msg[128];

  if (length >= sizeof(msg))
  {
    Serial.println("Payload demasiado grande");
    return;
  }

  memcpy(msg, payload, length);

  msg[length] = '\0';

  //
  // DEBUG
  //

  Serial.print("[");
  Serial.print(topic);
  Serial.print("] ");
  Serial.println(msg);

  //
  // CMD
  //

  if (strcmp(topic, TOPIC_CMD) == 0)
  {
    if (strcmp(msg, "jump") == 0)
    {
      startJump(currentSpeed);
    }

    else if (strncmp(msg, "jump:", 5) == 0)
    {
      int spd = atoi(msg + 5);

      if (spd >= 1 && spd <= 10)
      {
        startJump(spd);
      }
    }

    else if (strcmp(msg, "loop:on") == 0)
    {
      loopActive = true;

      lastJumpTime = 0;

      Serial.println("Loop ON");

      publishTelemetry();
    }

    else if (strcmp(msg, "loop:off") == 0)
    {
      loopActive = false;

      Serial.println("Loop OFF");

      publishTelemetry();
    }

    else if (strcmp(msg, "longjump:on") == 0)
    {
      startLongJump();
    }

    else if (strcmp(msg, "longjump:off") == 0)
    {
      stopLongJump();
    }
  }

  //
  // CONFIG
  //

  else if (strcmp(topic, TOPIC_CONFIG) == 0)
  {
    applyConfig(msg);
  }
}

//
// ─────────────────────────────────────────────
// MQTT RECONNECT (NON BLOCKING)
// ─────────────────────────────────────────────
//

void mqttReconnect()
{
  if (client.connected())
    return;

  unsigned long now = millis();

  if (now - lastReconnectAttempt < 5000)
    return;

  lastReconnectAttempt = now;

  Serial.println("Intentando MQTT...");

  bool ok = client.connect(
    "WemosServo01",
    mqtt_user,
    mqtt_password,
    TOPIC_STATUS,
    1,
    true,
    "offline"
  );

  if (ok)
  {
    Serial.println("MQTT conectado");

    client.publish(TOPIC_STATUS, "online", true);

    client.subscribe(TOPIC_CMD);
    client.subscribe(TOPIC_CONFIG);

    publishTelemetry();
  }
  else
  {
    Serial.print("MQTT fallo rc=");
    Serial.println(client.state());
  }
}

//
// ─────────────────────────────────────────────
// WIFI
// ─────────────────────────────────────────────
//

void connectWiFi()
{
  Serial.print("Conectando WiFi");

  WiFi.mode(WIFI_STA);

  WiFi.begin(ssid, wifiPassword);

  while (WiFi.status() != WL_CONNECTED)
  {
    delay(500);

    Serial.print(".");
  }

  Serial.println(" OK");

  Serial.print("IP: ");
  Serial.println(WiFi.localIP());
}

//
// ─────────────────────────────────────────────
// SETUP
// ─────────────────────────────────────────────
//

void setup()
{
  Serial.begin(115200);

  attachServo();

  moveServoUp();

  espClient.setInsecure();

  connectWiFi();

  client.setServer(mqtt_server, mqtt_port);

  client.setCallback(callback);

  mqttReconnect();

  publishTelemetry();
}

//
// ─────────────────────────────────────────────
// LOOP AUTOMATICO
// ─────────────────────────────────────────────
//

void processAutoJump()
{
  if (!loopActive)
    return;

  if (servoState != SERVO_IDLE)
    return;

  unsigned long now = millis();

  if (now - lastJumpTime >= currentInterval)
  {
    lastJumpTime = now;

    startJump(currentSpeed);
  }
}

//
// ─────────────────────────────────────────────
// HEARTBEAT
// ─────────────────────────────────────────────
//

void processHeartbeat()
{
  unsigned long now = millis();

  if (now - lastHeartbeat >= 30000)
  {
    lastHeartbeat = now;

    publishTelemetry();
  }
}

//
// ─────────────────────────────────────────────
// SAFETY CHECKS
// ─────────────────────────────────────────────
//

void safetyChecks()
{
  //
  // Si WiFi cae mientras está HOLD
  // retraer servo por seguridad
  //

  if (WiFi.status() != WL_CONNECTED)
  {
    if (servoState == SERVO_HOLD)
    {
      stopLongJump();
    }
  }
}

//
// ─────────────────────────────────────────────
// MAIN LOOP
// ─────────────────────────────────────────────
//

void loop()
{
  //
  // MQTT
  //

  mqttReconnect();

  client.loop();

  //
  // SERVO FSM
  //

  updateServo();

  //
  // AUTO LOOP
  //

  processAutoJump();

  //
  // HEARTBEAT
  //

  processHeartbeat();

  //
  // SAFETY
  //

  safetyChecks();
}
