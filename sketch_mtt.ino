/*
 * ServoClicker v2 – Wemos D1 Mini
 *
 * Novedades:
 *   - Loop interno: el Wemos ejecuta los saltos autónomamente
 *   - Recupera config via retained message al arrancar
 *   - LWT: publica "offline" automáticamente si pierde conexión
 *   - Telemetría: publica conteo de saltos y estado del loop
 *
 * Tópicos:
 *   SUB  roblox/cmd      → "jump:<speed>", "loop:on", "loop:off", "jump" (manual)
 *   SUB  roblox/config   → JSON: {"interval":1000,"speed":7}
 *   PUB  roblox/status   → "online" / "offline" (LWT)
 *   PUB  roblox/telemetry→ JSON: {"jumps":42,"looping":true,"interval":1000,"speed":5}
 */

#include <ESP8266WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <Servo.h>
#include <ArduinoJson.h>        // instalar: ArduinoJson by Benoit Blanchon

// ── CREDENCIALES ──────────────────────────────────────────────
const char* ssid         = "";
const char* wifiPassword = "";
const char* mqtt_server  = "";
const int   mqtt_port    = 8883;
const char* mqtt_user    = "";
const char* mqtt_password= "";
// ─────────────────────────────────────────────────────────────

// Posiciones servo
const int POS_UP   = 0;
const int POS_DOWN = 60;

// Estado interno
int   currentSpeed    = 5;
int   currentInterval = 1000;   // ms entre saltos
bool  loopActive      = false;
long  jumpCount       = 0;
unsigned long lastJumpTime = 0;

Servo servo;
WiFiClientSecure espClient;
PubSubClient client(espClient);

// ── Calcular delay según velocidad ────────────────────────────
int speedToDelay(int speed)
{
  if (speed < 1)  speed = 1;
  if (speed > 10) speed = 10;
  return 160 - (speed - 1) * 13;   // 160ms (lento) … 47ms (rápido)
}

// ── Ejecutar un salto ─────────────────────────────────────────
void doJump(int speed)
{
  int downMs = speedToDelay(speed);
  servo.write(POS_DOWN);
  delay(downMs);
  servo.write(POS_UP);
  jumpCount++;

  Serial.print("SALTO #");
  Serial.print(jumpCount);
  Serial.print("  speed=");
  Serial.print(speed);
  Serial.print("  downMs=");
  Serial.println(downMs);

  publishTelemetry();
}

// ── Publicar telemetría ───────────────────────────────────────
void publishTelemetry()
{
  StaticJsonDocument<128> doc;
  doc["jumps"]    = jumpCount;
  doc["looping"]  = loopActive;
  doc["interval"] = currentInterval;
  doc["speed"]    = currentSpeed;

  char buf[128];
  serializeJson(doc, buf);
  client.publish("roblox/telemetry", buf);   // no retained, es en tiempo real
}

// ── Parsear config JSON ────────────────────────────────────────
void applyConfig(const String& json)
{
  StaticJsonDocument<128> doc;
  DeserializationError err = deserializeJson(doc, json);
  if (err) { Serial.println("JSON inválido"); return; }

  if (doc.containsKey("interval")) currentInterval = doc["interval"];
  if (doc.containsKey("speed"))    currentSpeed    = doc["speed"];

  Serial.print("Config aplicada: interval=");
  Serial.print(currentInterval);
  Serial.print("  speed=");
  Serial.println(currentSpeed);
}

// ── Callback MQTT ──────────────────────────────────────────────
void callback(char* topic, byte* payload, unsigned int length)
{
  String msg;
  for (unsigned int i = 0; i < length; i++) msg += (char)payload[i];
  Serial.print("[");
  Serial.print(topic);
  Serial.print("] ");
  Serial.println(msg);

  String t = String(topic);

  if (t == "roblox/cmd")
  {
    if (msg == "jump")
      doJump(currentSpeed);

    else if (msg.startsWith("jump:"))
    {
      int spd = msg.substring(5).toInt();
      doJump(spd);
    }
    else if (msg == "loop:on")
    {
      loopActive = true;
      lastJumpTime = 0;    // dispara de inmediato
      Serial.println("Loop ACTIVADO");
      publishTelemetry();
    }
    else if (msg == "loop:off")
    {
      loopActive = false;
      Serial.println("Loop DESACTIVADO");
      publishTelemetry();
    }
  }
  else if (t == "roblox/config")
  {
    applyConfig(msg);
    publishTelemetry();
  }
}

// ── Reconexión MQTT con LWT ────────────────────────────────────
void reconnect()
{
  while (!client.connected())
  {
    Serial.println("Reconectando MQTT...");

    // LWT: si la conexión cae inesperadamente, HiveMQ publica "offline"
    // retained=true → la app lo lee al suscribirse aunque el Wemos ya esté muerto
    if (client.connect(
          "WemosServo01",
          mqtt_user,
          mqtt_password,
          "roblox/status",   // LWT topic
          1,                 // LWT QoS
          true,              // LWT retained
          "offline"))        // LWT payload
    {
      Serial.println("MQTT conectado");

      // Publicar estado online (también retained)
      client.publish("roblox/status", "online", true);

      // Suscripciones
      client.subscribe("roblox/cmd");
      client.subscribe("roblox/config");   // al suscribirse recibe el retained

      Serial.println("Esperando config retenida...");
    }
    else
    {
      Serial.print("Error: ");
      Serial.println(client.state());
      delay(5000);
    }
  }
}

// ── Setup ──────────────────────────────────────────────────────
void setup()
{
  Serial.begin(115200);

  servo.attach(D5);
  servo.write(POS_UP);

  WiFi.begin(ssid, wifiPassword);
  Serial.print("Conectando WiFi");
  while (WiFi.status() != WL_CONNECTED)
  {
    delay(500);
    Serial.print(".");
  }
  Serial.println(" OK");

  espClient.setInsecure();
  client.setServer(mqtt_server, mqtt_port);
  client.setCallback(callback);

  reconnect();
}

// ── Loop ───────────────────────────────────────────────────────
void loop()
{
  if (!client.connected()) reconnect();
  client.loop();

  // Loop autónomo: el Wemos ejecuta los saltos sin depender de la app
  if (loopActive)
  {
    unsigned long now = millis();
    if (now - lastJumpTime >= (unsigned long)currentInterval)
    {
      lastJumpTime = now;
      doJump(currentSpeed);
    }
  }
}
