#include <ESPAsyncWebServer.h>
#include <WiFi.h>
#include <ArduinoJson.h>
#include <esp_chip_info.h>

// SoftAP credentials
const char* apSsid = "TESTESP";
const char* apPassword = "testesp32";  // needs >=8 chars for WPA2

bool startAccessPoint() {
  WiFi.mode(WIFI_AP);
  WiFi.softAPsetHostname("esp32-preact");
  WiFi.softAP(apSsid, apPassword);

  IPAddress ip = WiFi.softAPIP();
  Serial.println("\n✓ WiFi SoftAP started!");
  Serial.printf("SSID: %s\n", apSsid);
  Serial.printf("IP Address: %s\n", ip.toString().c_str());
  return true;
}

AsyncWebServer server(80);

// Endpoint to get chip info
void handleChipInfo(AsyncWebServerRequest *request) {
  esp_chip_info_t chip_info;
  esp_chip_info(&chip_info);
  
  StaticJsonDocument<256> doc;
  doc["model"] = chip_info.model;
  doc["cores"] = chip_info.cores;
  doc["revision"] = chip_info.revision;
  doc["features"] = chip_info.features;
  doc["uptime_ms"] = millis();
  
  // Chip model name mapping
  const char* models[] = {
    "UNKNOWN", "ESP32", "ESP32-S2", "UNKNOWN", 
    "UNKNOWN", "ESP32-C3", "UNKNOWN", "UNKNOWN", 
    "UNKNOWN", "ESP32-S3"
  };
  
  doc["model_name"] = (chip_info.model < 10) ? models[chip_info.model] : "UNKNOWN";
  
  // Feature flags
  JsonObject features = doc.createNestedObject("features_available");
  features["embedded_flash"] = (chip_info.features & CHIP_FEATURE_EMB_FLASH) ? true : false;
  features["wifi"] = (chip_info.features & CHIP_FEATURE_WIFI_BGN) ? true : false;
  features["ble"] = (chip_info.features & CHIP_FEATURE_BLE) ? true : false;
  features["bt"] = (chip_info.features & CHIP_FEATURE_BT) ? true : false;
  
  String response;
  serializeJson(doc, response);
  
  request->send(200, "application/json", response);
}

void setup() {
  Serial.begin(115200);
  delay(1000);
  
  Serial.println("\n\n=== ESP32 Preact Test Server ===");
  
  if (!startAccessPoint()) {
    Serial.println("✗ Failed to start SoftAP");
    return;
  }
  
  // CORS headers
  DefaultHeaders::Instance().addHeader("Access-Control-Allow-Origin", "*");
  DefaultHeaders::Instance().addHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  DefaultHeaders::Instance().addHeader("Access-Control-Allow-Headers", "Content-Type");
  
  // Routes
  server.on("/api/chip-info", HTTP_GET, handleChipInfo);
  
  // Handle OPTIONS for CORS
  server.onNotFound([](AsyncWebServerRequest *request) {
    if (request->method() == HTTP_OPTIONS) {
      request->send(200);
    } else {
      request->send(404, "text/plain", "Not Found");
    }
  });
  
  server.begin();
  Serial.println("✓ Web server started on port 80");
}

void loop() {
  // Nothing needed here - async server handles everything
  delay(1000);
}
