#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <WiFiClientSecure.h>

#include <ESP8266HTTPClient.h>
#include <WiFiClientSecureBearSSL.h>

#include <ArduinoJson.h>

#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

#include "secrets.h"  // Contains WIFI_SSID, WIFI_PASSWORD, OPENAI_API_KEY

// ---------- Wi-Fi ----------
const char* ssid     = WIFI_SSID;
const char* password = WIFI_PASSWORD;

// ---------- OpenAI ----------
const char* OPENAI_API_HOST = "api.openai.com";
const int   OPENAI_API_PORT = 443;
const char* openaiApiKey    = OPENAI_API_KEY;
const char* OPENAI_MODEL    = "gpt-5-nano";

// ---------- LED ----------
const int LED_PIN = LED_BUILTIN; // many ESP8266 boards: LOW=ON, HIGH=OFF

// ---------- OLED (SSD1306 128x64 I2C) ----------
#define SCREEN_WIDTH   128
#define SCREEN_HEIGHT   64
#define OLED_RESET      -1
#define OLED_ADDR       0x3C

Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);

// Use GPIO numbers so it compiles on Generic ESP8266 too.
// If OLED is blank, try swapping these or use SDA=4 SCL=5 (NodeMCU default).
#define I2C_SDA 14   // GPIO14
#define I2C_SCL 12   // GPIO12

ESP8266WebServer server(80);

// ---------- State ----------
String topText = "Booting...";
String ipText  = "";

String lastPrompt = "";
String lastReply  = "";
String lastStatus = "Booting";

// ---------- Utilities ----------
String jsonEscape(const String& s) {
  String out;
  out.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    switch (c) {
      case '\\': out += "\\\\"; break;
      case '"':  out += "\\\""; break;
      case '\n': out += "\\n";  break;
      case '\r': out += "\\r";  break;
      case '\t': out += "\\t";  break;
      default:
        if ((uint8_t)c < 0x20) out += ' ';
        else out += c;
        break;
    }
  }
  return out;
}

String jsonUnescape(String s) {
  s.replace("\\n", "\n");
  s.replace("\\r", "\r");
  s.replace("\\t", "\t");
  s.replace("\\\"", "\"");
  s.replace("\\\\", "\\");
  return s;
}

static int findStringEnd(const String& s, int startQuoteIdx) {
  // startQuoteIdx must point at the opening '"'
  int i = startQuoteIdx + 1;
  while (i < (int)s.length()) {
    if (s[i] == '"' && s[i - 1] != '\\') return i;
    i++;
  }
  return -1;
}

// Pull ALL output_text segments from a Responses API JSON payload and concatenate.
// Uses ArduinoJson (robust to whitespace/format changes). Falls back to a tiny string scan if JSON parse fails.
String extractOutputText(const String& json) {
  // Parse once using ArduinoJson (recommended)
  {
    static DynamicJsonDocument doc(16384);
    doc.clear();

    DeserializationError err = deserializeJson(doc, json);
    if (!err) {
      // Convenience field sometimes present
      if (doc["output_text"].is<const char*>()) {
        const char* t = doc["output_text"];
        if (t && *t) return String(t);
      }

      String out;
      JsonArray output = doc["output"].as<JsonArray>();
      for (JsonVariant item : output) {
        // New schema: output[] items are usually messages; text lives in content[]
        JsonArray content = item["content"].as<JsonArray>();
        for (JsonVariant c : content) {
          const char* type = c["type"] | "";
          if (strcmp(type, "output_text") == 0) {
            const char* text = c["text"];
            if (text) out += String(text);
          } else if (strcmp(type, "refusal") == 0) {
            // If a model refuses, show the refusal text so you don't get "No output text"
            const char* refusal = c["refusal"];
            if (refusal) out += String(refusal);
          }
        }

        // Edge case: output[] may contain output_text items directly
        const char* directType = item["type"];
        if (directType && strcmp(directType, "output_text") == 0) {
          const char* text = item["text"];
          if (text) out += String(text);
        }
      }

      return out;
    }

    Serial.print("deserializeJson() failed: ");
    Serial.println(err.c_str());
  }

  // Minimal fallback: try to find any "output_text" string field in the raw JSON.
  int k = json.indexOf("\"output_text\"");
  if (k >= 0) {
    int colon = json.indexOf(':', k);
    if (colon >= 0) {
      int q1 = json.indexOf('"', colon);
      if (q1 >= 0) {
        int q2 = findStringEnd(json, q1);
        if (q2 > q1) {
          String out = json.substring(q1 + 1, q2);
          out.replace("\\n", "\n");
          out.replace("\\\"", "\"");
          out.replace("\\\\", "\\");
          return out;
        }
      }
    }
  }

  return "";
}

// If there’s an API error, pull "message" if present (robust JSON parse).
String extractErrorMessage(const String& json) {
  static DynamicJsonDocument doc(4096);
  doc.clear();

  DeserializationError err = deserializeJson(doc, json);
  if (!err) {
    if (doc["error"]["message"].is<const char*>()) {
      const char* msg = doc["error"]["message"];
      if (msg && *msg) return String(msg);
    }
    return "";
  }

  // Last resort: keep the previous behavior
  int e = json.indexOf("\"error\"");
  if (e < 0) return "";

  int m = json.indexOf("\"message\":", e);
  if (m < 0) return "API error";
  int q1 = json.indexOf('"', m + 10);
  if (q1 < 0) return "API error";
  int q2 = findStringEnd(json, q1);
  if (q2 < 0) return "API error";

  return jsonUnescape(json.substring(q1 + 1, q2));
}

// Read entire HTTP body reliably (handles slow arrival) with a simple timeout loop.
String readHttpBody(WiFiClientSecure& client, uint32_t timeoutMs) {
  uint32_t start = millis();
  String payload;

  while (millis() - start < timeoutMs) {
    while (client.available()) {
      char c = (char)client.read();
      payload += c;
      start = millis();
    }
    if (!client.connected()) break;
    delay(5);
  }
  return payload;
}

// ---------- OLED ----------
void updateOLED() {
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, 0);

  const int charsPerLine = 21;
  const int lineHeightPx = 8; // default font at textSize=1
  const int totalLines = SCREEN_HEIGHT / lineHeightPx; // 64px -> 8 lines
  const int headerLines = 2; // status/ip + divider
  const int maxContentLines = max(0, totalLines - headerLines);

  // Line 1: status / ip
  String header = lastStatus;
  header.replace("\r", "");
  header.replace("\n", " ");
  header.trim();
  if (ipText.length() > 0) {
    if (header.length() > 0) header += " / ";
    header += ipText;
  }
  if (header.length() > charsPerLine) header = header.substring(0, charsPerLine);
  display.println(header);

  // Line 2: divider
  display.println("---------------------");

  // Remaining lines: wrapped content
  String t = topText;
  t.replace("\r", "");
  t.replace("\n", " ");
  t.trim();

  int start = 0;
  for (int line = 0; line < maxContentLines && start < (int)t.length(); line++) {
    while (start < (int)t.length() && t[start] == ' ') start++;
    if (start >= (int)t.length()) break;

    int end = min(start + charsPerLine, (int)t.length());
    int next = end;

    if (end < (int)t.length()) {
      int lastSpace = t.lastIndexOf(' ', end - 1);
      if (lastSpace > start) {
        end = lastSpace;
        next = lastSpace + 1;
      }
    }

    String lineText = t.substring(start, end);
    lineText.trim();
    display.println(lineText);
    start = next;
  }

  display.display();
}

// ---------- OpenAI (Responses API) ----------
String callOpenAI(const String& prompt) {
  // BearSSL client
  std::unique_ptr<BearSSL::WiFiClientSecure> client(new BearSSL::WiFiClientSecure);
  client->setInsecure(); // OK for quick testing; for production, pin a cert/fingerprint.

  HTTPClient https;

  if (!https.begin(*client, "https://api.openai.com/v1/responses")) {
    lastStatus = "HTTPS fail";
    return "HTTPS begin failed";
  }

  https.addHeader("Content-Type", "application/json");
  https.addHeader("Authorization", "Bearer " + String(openaiApiKey));
  // If you ever need org/project routing, add headers here (usually not required):
  // https.addHeader("OpenAI-Organization", "org_...");
  // https.addHeader("OpenAI-Project", "proj_...");

  String body =
    String("{") +
      "\"model\":\"" + String(OPENAI_MODEL) + "\"," +
      "\"input\":\"" + jsonEscape(prompt) + "\"," +
      "\"reasoning\":{\"effort\":\"low\"}," +
      "\"text\":{\"verbosity\":\"low\"}," +
      "\"max_output_tokens\":192" +
    "}";

  int httpCode = https.POST(body);
  String payload = https.getString();
  https.end();

  Serial.println("HTTP " + String(httpCode));
  if (httpCode <= 0) {
    lastStatus = "HTTP fail";
    Serial.println("HTTPS error: " + https.errorToString(httpCode));
    return "HTTP failed";
  }

  // Success path: pull assistant text
  if (httpCode >= 200 && httpCode < 300) {
    String text = extractOutputText(payload);
    if (text.length() > 0) {
      lastStatus = "OK";
      return text;
    }

    // Helpful fallback: print payload for debugging
    lastStatus = "No text";
    Serial.println("No text extracted. Payload:");
    Serial.println(payload);
    return "No output text";
  }

  // Error path: try to extract message; otherwise print full payload
  String err = extractErrorMessage(payload);
  if (err.length() > 0) {
    lastStatus = "API err";
    return err;
  }

  Serial.println("API error payload:");
  Serial.println(payload);
  lastStatus = "API err";
  return "API error";
}

// ---------- HTTP handlers ----------
void handleRoot() {
  String html =
    "<!DOCTYPE html><html><head><meta charset='utf-8'/>"
    "<title>ESP8266 OpenAI OLED</title></head><body>"
    "<h1>ESP8266 OpenAI OLED</h1>"
    "<p><b>Status:</b> " + lastStatus + "</p>"
    "<form method='POST' action='/ask'>"
    "Prompt:<br>"
    "<input type='text' name='prompt' size='40' value='" + lastPrompt + "'><br><br>"
    "<input type='submit' value='Ask'>"
    "</form><hr/>"
    "<h3>Last reply:</h3><pre>" + lastReply + "</pre>"
    "<hr/><p>IP: " + ipText + "</p>"
    "</body></html>";

  server.send(200, "text/html", html);
}

void handleAsk() {
  // If you truly only ever want "test", hardcode it:
  // String prompt = "test";

  String prompt = server.hasArg("prompt") ? server.arg("prompt") : "test";
  if (prompt.length() == 0) prompt = "test";

  lastPrompt = prompt;

  lastStatus = "Asking";
  topText = prompt;
  updateOLED();

  digitalWrite(LED_PIN, LOW);
  String reply = callOpenAI(prompt);
  digitalWrite(LED_PIN, HIGH);

  lastReply = reply;

  topText = reply;
  updateOLED();

  server.sendHeader("Location", "/");
  server.send(303);
}

void setup() {
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, HIGH);

  Serial.begin(115200);

  Wire.begin(I2C_SDA, I2C_SCL);

  if (!display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR)) {
    while (true) delay(1000);
  }

  lastStatus = "WiFi";
  topText = "Connecting...";
  updateOLED();

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, password);

  while (WiFi.status() != WL_CONNECTED) delay(300);

  ipText = WiFi.localIP().toString();
  lastStatus = "Ready";
  topText = "Ready";
  updateOLED();

  server.on("/", HTTP_GET, handleRoot);
  server.on("/ask", HTTP_POST, handleAsk);
  server.begin();
}

void loop() {
  server.handleClient();
}
