#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <DNSServer.h>
#include <ESP8266HTTPClient.h>
#include <ESP8266httpUpdate.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <LittleFS.h>
#include <time.h>
#include <Wire.h>
#include <U8g2lib.h>
#include "nijika.h"

#define FIRMWARE_VERSION "v0.0.6"
#define GH_REPO "Debagnik/project-tenki"

const char* CONFIG_FILE = "/config.json";
const byte DNS_PORT = 53;
IPAddress apIP(192, 168, 4, 1);

DNSServer dnsServer;
ESP8266WebServer server(80);

struct Config {
  String ssid = "";
  String password = "";
  String apiKey = "";
  String zipCode = "";
  String countryCode = "US";
  String units = "metric";
  String timeFormat = "12";
  String updateChannel = "stable";
  unsigned long refreshMin = 30;
};
Config settings;

String cityName = "--";
String temperature = "--";
String humidity = "--";
String condition = "Loading...";
unsigned long lastWeatherUpdate = 0;
long gmtOffset_sec = 19800;
const int daylightOffset_sec = 0;
bool isSetupMode = false;

U8G2_SH1106_128X64_NONAME_F_SW_I2C u8g2(U8G2_R0, 5, 4, U8X8_PIN_NONE);

void loadConfig();
void saveConfig();
void startSetupMode();
void handleRootForm();
void handleSaveConfig();
void handleForcedResetRoute();
bool connectAndVerify();
void fetchWeather();
void updateDisplay();
void showStatus(String msg1, String msg2 = "");
String cleanString(String str);
void checkOTA();

void setup() {
  Serial.begin(115200);
  delay(500);

  u8g2.setI2CAddress(0x3C * 2);
  u8g2.begin();
  u8g2.clearBuffer();
  u8g2.drawXBMP(32, 0, 64, 64, nijika_bitmap);
  u8g2.sendBuffer();
  delay(5000); 

  u8g2.clearBuffer();
  showStatus("Booting System...");

  if (!LittleFS.begin()) {
    LittleFS.format();
    LittleFS.begin();
  }
  
  loadConfig();

  if (LittleFS.exists("/forcesetup.txt")) {
    LittleFS.remove("/forcesetup.txt");
    startSetupMode();
    return;
  }

  if (settings.ssid.length() > 0) {
    showStatus("Connecting WiFi...", settings.ssid);
    if (connectAndVerify()) {
      isSetupMode = false;
      WiFi.mode(WIFI_STA); 
      
      showStatus("Checking OTA...");
      checkOTA();

      server.on("/", HTTP_GET, handleRootForm);
      server.on("/save", HTTP_POST, handleSaveConfig);
      server.on("/reset-device", HTTP_GET, handleForcedResetRoute);
      server.begin();

      showStatus("Syncing Time...");
      configTime(gmtOffset_sec, daylightOffset_sec, "pool.ntp.org", "time.nist.gov");
      fetchWeather();
      return;
    }
  }
  startSetupMode();
}

void loop() {
  server.handleClient();

  if (Serial.available() > 0) {
    String input = Serial.readStringUntil('\n');
    input.trim();
    if (input.equalsIgnoreCase("reset") || input.equalsIgnoreCase("r")) ESP.restart();
    if (input.equalsIgnoreCase("setup") || input.equalsIgnoreCase("s")) handleForcedResetRoute();
  }

  if (isSetupMode) {
    dnsServer.processNextRequest();
    static unsigned long lastTick = 0;
    if (millis() - lastTick > 3000) {
      static bool toggle = false;
      toggle = !toggle;
      if (toggle) showStatus("SETUP MODE ACTIVE", "Connect to Hotspot");
      else showStatus("WiFi: WeatherClock-Setup", "Open: 192.168.4.1");
      lastTick = millis();
    }
  } else {
    unsigned long intervalMs = settings.refreshMin * 60 * 1000;
    if (millis() - lastWeatherUpdate >= intervalMs || lastWeatherUpdate == 0) {
      if (WiFi.status() == WL_CONNECTED) fetchWeather();
      else WiFi.begin(settings.ssid.c_str(), settings.password.c_str());
    }
    updateDisplay();
    delay(1000);
  }
}

void checkOTA() {
  if (WiFi.status() != WL_CONNECTED) return;
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  
  String url = String("https://api.github.com/repos/") + GH_REPO + "/releases";
  http.begin(client, url);
  http.addHeader("User-Agent", "WeatherClock");

  if (http.GET() == HTTP_CODE_OK) {
    JsonDocument filter;
    filter[0]["tag_name"] = true;
    filter[0]["prerelease"] = true;
    filter[0]["assets"][0]["browser_download_url"] = true;
    
    JsonDocument doc;
    deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter));
    
    String targetVer = "";
    String downloadUrl = "";
    
    for (JsonObject repo : doc.as<JsonArray>()) {
      bool isPre = repo["prerelease"];
      if (settings.updateChannel == "stable" && isPre) continue;
      
      targetVer = repo["tag_name"].as<String>();
      if (repo["assets"].size() > 0) {
        downloadUrl = repo["assets"][0]["browser_download_url"].as<String>();
      }
      break; 
    }
    
    if (targetVer != "" && targetVer != FIRMWARE_VERSION && downloadUrl != "") {
      showStatus("Updating Firmware", targetVer);
      ESPhttpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
      t_httpUpdate_return ret = ESPhttpUpdate.update(client, downloadUrl);
      if (ret == HTTP_UPDATE_FAILED) showStatus("OTA Failed", ESPhttpUpdate.getLastErrorString());
      delay(2000);
    }
  }
  http.end();
}

void startSetupMode() {
  isSetupMode = true;
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAPConfig(apIP, apIP, IPAddress(255, 255, 255, 0));
  WiFi.softAP("WeatherClock-Setup");
  dnsServer.setErrorReplyCode(DNSReplyCode::NoError);
  dnsServer.start(DNS_PORT, "*", apIP);
  server.on("/", HTTP_GET, handleRootForm);
  server.on("/save", HTTP_POST, handleSaveConfig);
  server.on("/reset-device", HTTP_GET, handleForcedResetRoute);
  server.onNotFound(handleRootForm); 
  server.begin();
  showStatus("WiFi: WeatherClock-Setup", "Open: 192.168.4.1");
}

void handleRootForm() {
  String html;
  html.reserve(3500);
  html += F("<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width, initial-scale=1'>"
            "<style>body{font-family:Arial,sans-serif;margin:20px;background:#f4f6f9;color:#333;}"
            ".card{background:white;padding:25px;border-radius:12px;box-shadow:0 4px 15px rgba(0,0,0,0.1);max-width:400px;margin:auto;}"
            "h2{color:#2c3e50;text-align:center;margin-top:0;}"
            "label{font-weight:bold;display:block;margin:12px 0 6px;font-size:14px;}"
            "input,select{width:100%;padding:10px;box-sizing:border-box;border:1px solid #ccc;border-radius:6px;font-size:15px;background:#fff;}"
            "button{width:100%;padding:12px;background:#3498db;color:white;border:none;border-radius:6px;font-size:16px;cursor:pointer;margin-top:20px;font-weight:bold;}"
            "button:hover{background:#2980b9;}"
            ".reset-lnk{display:block;text-align:center;margin-top:20px;font-size:13px;color:#e74c3c;text-decoration:none;}</style>"
            "<script>function chkC(){ var d=document.getElementById('cCust'); if(document.getElementById('cSel').value==='OTHER'){d.style.display='block';}else{d.style.display='none';} }</script>"
            "</head><body onload='chkC()'>"
            "<div class='card'><h2>Weather Clock Setup</h2><form action='/save' method='POST'>");
  
  html += "<label>WiFi SSID</label><input type='text' name='ssid' value='" + settings.ssid + "' required>";
  html += "<label>WiFi Password</label><input type='password' name='pass' value='" + settings.password + "'>";
  html += "<label>OpenWeather API Key</label><input type='text' name='key' value='" + settings.apiKey + "' required>";
  html += "<label>Zip Code</label><input type='text' name='zip' value='" + settings.zipCode + "' required>";
  
  html += F("<label>Country</label><select name='country' id='cSel' onchange='chkC()'>");
  static const char* topCountries[] = {"US", "IN", "GB", "CA", "AU", "DE", "FR", "JP", "CN", "IT", "BR", "ZA", "MX", "ES", "RU", "KR", "NL", "SE", "CH", "SG"};
  
  bool isTopCountry = false;
  for (const char* c : topCountries) {
    if (settings.countryCode == String(c)) isTopCountry = true;
    html += "<option value='" + String(c) + "'" + String((settings.countryCode == String(c)) ? " selected" : "") + ">" + String(c) + "</option>";
  }
  
  html += "<option value='OTHER'" + String((!isTopCountry && settings.countryCode.length() > 0) ? " selected" : "") + ">Other (Enter Code)</option></select>";
  html += "<div id='cCust' style='display:none;'><label>2-Letter Country Code</label>";
  html += "<input type='text' name='country_custom' maxlength='2' pattern='[A-Za-z]{2}' placeholder='e.g. NZ' value='" + String((!isTopCountry && settings.countryCode.length() > 0) ? settings.countryCode : "") + "'></div>";

  html += F("<label>Unit System</label><select name='units'>");
  html += "<option value='metric'" + String(settings.units == "metric" ? " selected" : "") + ">Celsius (Metric)</option>";
  html += "<option value='imperial'" + String(settings.units == "imperial" ? " selected" : "") + ">Fahrenheit (Imperial)</option></select>";

  html += F("<label>Time Format</label><select name='timeFmt'>");
  html += "<option value='24'" + String(settings.timeFormat == "24" ? " selected" : "") + ">24-Hour (Military)</option>";
  html += "<option value='12'" + String(settings.timeFormat == "12" ? " selected" : "") + ">12-Hour (AM/PM)</option></select>";

  html += F("<label>Update Channel</label><select name='chan'>");
  html += "<option value='stable'" + String(settings.updateChannel == "stable" ? " selected" : "") + ">Stable (Recommended)</option>";
  html += "<option value='beta'" + String(settings.updateChannel == "beta" ? " selected" : "") + ">Pre-release (Beta)</option></select>";

  html += F("<label>API Update Frequency</label><select name='refresh'>");
  int intervals[] = {30, 60, 240};
  String labels[] = {"30 Minutes", "1 Hour", "4 Hours"};
  for (int i = 0; i < 3; i++) html += "<option value='" + String(intervals[i]) + "'" + String((settings.refreshMin == intervals[i]) ? " selected" : "") + ">" + labels[i] + "</option>";
  
  html += F("</select><button type='submit'>Save & Connect</button></form>");
  if (!isSetupMode) html += F("<a class='reset-lnk' href='/reset-device' onclick=\"return confirm('Force clock into Setup Mode?')\">Force Setup Hotspot</a>");
  html += F("</div></body></html>");
  server.send(200, "text/html", html);
}

void handleSaveConfig() {
  if (server.hasArg("ssid")) settings.ssid = server.arg("ssid");
  if (server.hasArg("pass")) settings.password = server.arg("pass");
  if (server.hasArg("key")) settings.apiKey = server.arg("key");
  if (server.hasArg("zip")) settings.zipCode = server.arg("zip");
  if (server.hasArg("units")) settings.units = server.arg("units");
  if (server.hasArg("timeFmt")) settings.timeFormat = server.arg("timeFmt"); 
  if (server.hasArg("chan")) settings.updateChannel = server.arg("chan"); 
  if (server.hasArg("refresh")) settings.refreshMin = server.arg("refresh").toInt();
  if (server.hasArg("country")) {
    String cCode = server.arg("country");
    if (cCode == "OTHER" && server.hasArg("country_custom")) {
      settings.countryCode = server.arg("country_custom");
      settings.countryCode.toUpperCase();
    } else settings.countryCode = cCode;
  }
  
  server.send(200, "text/html", F("<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width, initial-scale=1'><style>body{font-family:Arial,sans-serif;text-align:center;padding-top:50px;background:#f4f6f9;}.msg{background:white;padding:30px;border-radius:8px;display:inline-block;box-shadow:0 2px 10px rgba(0,0,0,0.05);}</style></head><body><div class='msg'><h2>Settings Accepted!</h2><p>Verifying... Check screen.</p></div></body></html>"));
  delay(1000);
  showStatus("Validating Target...", settings.ssid);
  
  if (connectAndVerify()) {
    saveConfig();
    isSetupMode = false;
    WiFi.mode(WIFI_STA);
    server.on("/", HTTP_GET, handleRootForm);
    server.on("/save", HTTP_POST, handleSaveConfig);
    server.on("/reset-device", HTTP_GET, handleForcedResetRoute);
    server.begin();
    configTime(gmtOffset_sec, daylightOffset_sec, "pool.ntp.org", "time.nist.gov");
    fetchWeather();
  } else {
    showStatus("Validation Failed", "Check Credentials");
    delay(3000);
    startSetupMode();
  }
}

void handleForcedResetRoute() {
  server.send(200, "text/html", F("<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width, initial-scale=1'><style>body{font-family:Arial,sans-serif;text-align:center;padding-top:50px;background:#f4f6f9;}.msg{background:white;padding:30px;border-radius:8px;display:inline-block;box-shadow:0 2px 10px rgba(0,0,0,0.05);}</style></head><body><div class='msg'><h2>Device Wiped!</h2><p>Connect to hotspot <b>WeatherClock-Setup</b>.</p></div></body></html>"));
  server.client().flush();
  delay(1000);
  if (LittleFS.exists(CONFIG_FILE)) LittleFS.remove(CONFIG_FILE);
  settings = Config(); 
  File flagFile = LittleFS.open("/forcesetup.txt", "w");
  if (flagFile) { flagFile.print("1"); flagFile.close(); }
  ESP.restart();
}

bool connectAndVerify() {
  WiFi.disconnect();
  delay(100);
  WiFi.begin(settings.ssid.c_str(), settings.password.c_str()); 
  int counter = 0;
  while (WiFi.status() != WL_CONNECTED && counter < 30) { delay(500); counter++; }
  if (WiFi.status() != WL_CONNECTED) return false;
  
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  if (http.begin(client, "https://api.openweathermap.org/data/2.5/weather?zip=" + settings.zipCode + "," + settings.countryCode + "&appid=" + settings.apiKey)) {
    int httpCode = http.GET();
    http.end();
    if (httpCode == HTTP_CODE_OK) return true; 
  }
  return false;
}

void fetchWeather() {
  if (WiFi.status() != WL_CONNECTED) return;
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  if (http.begin(client, "https://api.openweathermap.org/data/2.5/weather?zip=" + settings.zipCode + "," + settings.countryCode + "&units=" + settings.units + "&appid=" + settings.apiKey)) {
    if (http.GET() == HTTP_CODE_OK) {
      JsonDocument doc;
      if (!deserializeJson(doc, cleanString(http.getString()))) {
        temperature = String((float)doc["main"]["temp"], 1) + (settings.units == "metric" ? "C" : "F");
        humidity = String((int)doc["main"]["humidity"]) + "%";
        condition = String((const char*)doc["weather"][0]["main"]);
        if (doc["name"]) cityName = cleanString(String((const char*)doc["name"]));
        lastWeatherUpdate = millis();
        if ((long)doc["timezone"] != gmtOffset_sec) {
          gmtOffset_sec = doc["timezone"];
          configTime(gmtOffset_sec, daylightOffset_sec, "pool.ntp.org", "time.nist.gov");
        }
      }
    }
    http.end();
  }
}

void loadConfig() {
  if (!LittleFS.exists(CONFIG_FILE)) return;
  File configFile = LittleFS.open(CONFIG_FILE, "r");
  if (!configFile) return;
  JsonDocument doc;
  if (!deserializeJson(doc, configFile)) {
    settings.ssid = doc["ssid"] | "";
    settings.password = doc["password"] | "";
    settings.apiKey = doc["apiKey"] | "";
    settings.zipCode = doc["zipCode"] | "";
    settings.countryCode = doc["countryCode"] | "US";
    settings.units = doc["units"] | "metric";
    settings.timeFormat = doc["timeFmt"] | "12";
    settings.updateChannel = doc["chan"] | "stable";
    settings.refreshMin = doc["refreshMin"] | 30;
  }
  configFile.close();
}

void saveConfig() {
  File configFile = LittleFS.open(CONFIG_FILE, "w");
  if (!configFile) return;
  JsonDocument doc;
  doc["ssid"] = settings.ssid;
  doc["password"] = settings.password;
  doc["apiKey"] = settings.apiKey;
  doc["zipCode"] = settings.zipCode;
  doc["countryCode"] = settings.countryCode;
  doc["units"] = settings.units;
  doc["timeFmt"] = settings.timeFormat;
  doc["chan"] = settings.updateChannel;
  doc["refreshMin"] = settings.refreshMin;
  serializeJson(doc, configFile);
  configFile.close();
}

void updateDisplay() {
  time_t now = time(nullptr);
  struct tm* timeinfo = localtime(&now);
  char timeStr[10], ampmStr[4] = "", dateStr[15];
  
  if (settings.timeFormat == "12") {
    strftime(timeStr, sizeof(timeStr), "%I:%M:%S", timeinfo);
    strftime(ampmStr, sizeof(ampmStr), "%p", timeinfo);
  } else strftime(timeStr, sizeof(timeStr), "%H:%M:%S", timeinfo);
  
  strftime(dateStr, sizeof(dateStr), "%a, %d %b", timeinfo);
  
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x10_tf);
  u8g2.drawStr(0, 9, dateStr);
  u8g2.drawStr(max(0, 128 - u8g2.getStrWidth(cityName.c_str())), 9, cityName.c_str());
  u8g2.drawHLine(0, 12, 128);
  
  u8g2.setFont(u8g2_font_logisoso16_tr);
  int clockLen = u8g2.getStrWidth(timeStr);
  int ampmLen = 0;
  
  if (settings.timeFormat == "12") {
    u8g2.setFont(u8g2_font_6x10_tf); 
    ampmLen = u8g2.getStrWidth(ampmStr) + 2; 
  }
  
  int startX = max(0, (128 - (clockLen + ampmLen)) / 2);
  u8g2.setFont(u8g2_font_logisoso16_tr);
  u8g2.drawStr(startX, 33, timeStr);
  
  if (settings.timeFormat == "12") {
    u8g2.setFont(u8g2_font_6x10_tf);
    u8g2.drawStr(startX + clockLen + 2, 33, ampmStr);
  }
  
  u8g2.drawHLine(0, 37, 128);
  u8g2.setFont(u8g2_font_6x10_tf);
  u8g2.drawStr(0, 49, ("Temp: " + temperature).c_str());
  u8g2.drawStr(68, 49, ("Hum: " + humidity).c_str());
  u8g2.drawStr(0, 61, ("Cond: " + condition).c_str());
  u8g2.sendBuffer();
}

void showStatus(String msg1, String msg2) {
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x10_tf);
  u8g2.drawStr(max(0, (128 - u8g2.getStrWidth(msg1.c_str())) / 2), 28, msg1.c_str());
  if (msg2.length() > 0) u8g2.drawStr(max(0, (128 - u8g2.getStrWidth(msg2.c_str())) / 2), 45, msg2.c_str());
  u8g2.sendBuffer();
}

String cleanString(String str) {
  String out = "";
  for (unsigned int i = 0; i < str.length(); i++) {
    char c = str.charAt(i);
    if ((unsigned char)c >= 32 && (unsigned char)c <= 126) out += c;
  }
  return out;
}