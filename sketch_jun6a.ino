#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiManager.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <Update.h>
#include <time.h>

// --- USER DEFINED URL ---
// MUST BE THE 'RAW' URL OF YOUR GIST
const char* GIST_RAW_URL = "https://gist.githubusercontent.com/Telmeier/c8299898f0cd224551bad47cf1787b1f/raw/7181860b321db3f42a45005b02939cc1748327c7/config.json";

// --- PINS (XIAO ESP32-S3) ---
const int LED1 = D1;
const int LED2 = D2;
const int LED3 = D3;

// --- PWM SETTINGS ---
const int freq = 5000;
const int resolution = 8;

Preferences prefs;

// Global Config Variables
float current_version = 0.0;
String hibernate_str = "0";
bool use_sunset = false;
String on_time_str = "08:00 PM";
float duration_hours = 8.0;
int brightness_percent = 100;
double latitude = 0.0;
double longitude = 0.0;
long utcOffset = 0; // Tracks the local timezone offset

void setup() {
  Serial.begin(115200);
  
  // Initialize PWM (Updated for ESP32 Core 3.x)
  ledcAttach(LED1, freq, resolution);
  ledcAttach(LED2, freq, resolution);
  ledcAttach(LED3, freq, resolution);

  prefs.begin("config", false);
  loadPreferences();

  // WiFi Setup via AP Manager (10 attempts / Timeout)
  WiFiManager wm;
  wm.setConfigPortalTimeout(120); // 2 minutes to enter via phone
  wm.setConnectRetries(10);       // Max 10 attempts
  
  // Broadcasts "XIAO_Solar_Setup" if it can't find a known network
  bool connected = wm.autoConnect("XIAO_Solar_Setup");

  if (connected) {
    Serial.println("WiFi Connected.");
    
    // Auto-locate and grab Timezone if missing
    if (latitude == 0.0 || longitude == 0.0 || utcOffset == 0) {
      getLocationViaIP();
    }
    
    // Sync internal clock using the UTC offset
    syncTime();
    
    // Download Gist and trigger OTA if needed
    fetchGistAndUpdate();
    
    // Disconnect WiFi to save solar battery
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  } else {
    Serial.println("WiFi Failed. Using last known offline settings.");
    WiFi.mode(WIFI_OFF);
  }

  // --- CORE EXECUTION LOGIC ---
  time_t now;
  time(&now);

  // 1. Check Hibernation
  if (hibernate_str != "0") {
    time_t hib_time = parseTimeStringToEpoch(hibernate_str, true); 
    if (hib_time > now) {
      Serial.println("Hibernating. Waking in 1 hour to check for updates...");
      goToDeepSleep(3600); // Wake briefly every hour to check Gist
    }
  }

  // 2. Determine Start Time (Sunset or Gist Time)
  time_t target_start_time;
  if (use_sunset) {
    target_start_time = getSunsetTimeEpoch();
  } else {
    target_start_time = parseTimeStringToEpoch(on_time_str, false); 
  }

  time_t target_end_time = target_start_time + (duration_hours * 3600);

  // 3. Compare current time to the active window
  if (now < target_start_time) {
    // Too early -> Sleep until start time
    long sleep_seconds = target_start_time - now;
    Serial.printf("Too early. Sleeping for %ld seconds until start time.\n", sleep_seconds);
    goToDeepSleep(sleep_seconds);
  } 
  else if (now >= target_start_time && now < target_end_time) {
    // Within window -> Run Flicker for remaining duration
    long run_duration_seconds = target_end_time - now;
    Serial.printf("Starting Flicker cycle. Running for %ld seconds.\n", run_duration_seconds);
    runFlicker(run_duration_seconds);
    
    // After running, sleep until TOMORROW's start time to complete the 24hr cycle.
    long remaining_sleep = (24 * 3600) - (duration_hours * 3600);
    goToDeepSleep(remaining_sleep);
  } 
  else {
    // Woke up after the window closed -> Sleep until tomorrow's start time
    time_t tomorrow_start = target_start_time + (24 * 3600);
    long sleep_seconds = tomorrow_start - now;
    Serial.println("Missed the window. Sleeping until tomorrow.");
    goToDeepSleep(sleep_seconds);
  }
}

void loop() {
  // Empty. Everything is handled in setup() and deep sleep.
}

// ==========================================
// CORE FUNCTIONS
// ==========================================

void runFlicker(long runSeconds) {
  unsigned long startMillis = millis();
  unsigned long durationMillis = runSeconds * 1000UL;

  while (millis() - startMillis < durationMillis) {
    // Random flicker logic scaled by brightness %
    int maxPwm = (255 * brightness_percent) / 100;
    
    // Only flicker within the scaled limit (Updated for ESP32 Core 3.x)
    ledcWrite(LED1, random(maxPwm / 2, maxPwm));
    ledcWrite(LED2, random(maxPwm / 2, maxPwm));
    ledcWrite(LED3, random(maxPwm / 2, maxPwm));

    delay(random(30, 150)); // Random flicker speed
  }
  
  // Turn off LEDs before sleep
  ledcWrite(LED1, 0);
  ledcWrite(LED2, 0);
  ledcWrite(LED3, 0);
}

void fetchGistAndUpdate() {
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.begin(GIST_RAW_URL);
  
  int httpCode = http.GET();
  if (httpCode == HTTP_CODE_OK) {
    String payload = http.getString();
    JsonDocument doc;
    DeserializationError error = deserializeJson(doc, payload);

    if (!error) {
      float gist_version = doc["version"];
      String bin_url = doc["ota_bin_url"].as<String>();
      
      // Update NVS Settings
      hibernate_str = doc["hibernate"].as<String>();
      use_sunset = doc["use_sunset"].as<bool>();
      on_time_str = doc["on_time"].as<String>();
      duration_hours = doc["duration_hours"].as<float>();
      brightness_percent = doc["brightness_percent"].as<int>();
      
      if (doc["lat"].as<double>() != 0.0) latitude = doc["lat"].as<double>();
      if (doc["lon"].as<double>() != 0.0) longitude = doc["lon"].as<double>();
      
      savePreferences();

      // Handle OTA
      if (gist_version > current_version) {
        Serial.println("New version found! Starting OTA...");
        current_version = gist_version;
        prefs.putFloat("version", current_version);
        performOTA(bin_url);
      }
    }
  }
  http.end();
}

void performOTA(String bin_url) {
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.begin(bin_url);
  int httpCode = http.GET();
  
  if (httpCode == HTTP_CODE_OK) {
    int contentLength = http.getSize();
    bool canBegin = Update.begin(contentLength);
    if (canBegin) {
      WiFiClient& client = http.getStream();
      size_t written = Update.writeStream(client);
      if (written == contentLength) {
        if (Update.end()) {
          Serial.println("OTA Success! Rebooting...");
          ESP.restart();
        }
      }
    }
  }
  http.end();
}

void getLocationViaIP() {
  HTTPClient http;
  http.begin("http://ip-api.com/json/?fields=lat,lon,offset");
  int httpCode = http.GET();
  if (httpCode == HTTP_CODE_OK) {
    JsonDocument doc;
    deserializeJson(doc, http.getString());
    latitude = doc["lat"];
    longitude = doc["lon"];
    utcOffset = doc["offset"]; 
    
    savePreferences();
  }
  http.end();
}

void syncTime() {
  // Feed the offset directly into configTime
  configTime(utcOffset, 0, "pool.ntp.org", "time.nist.gov");
  struct tm timeinfo;
  while (!getLocalTime(&timeinfo, 5000)) {
    Serial.println("Waiting for NTP time sync...");
  }
}

time_t getSunsetTimeEpoch() {
  HTTPClient http;
  String url = "https://api.sunrise-sunset.org/json?lat=" + String(latitude, 6) + "&lng=" + String(longitude, 6) + "&formatted=0";
  http.begin(url);
  
  int httpCode = http.GET();
  time_t sunset_epoch = 0;
  
  if (httpCode == HTTP_CODE_OK) {
    JsonDocument doc;
    deserializeJson(doc, http.getString());
    String sunset_iso = doc["results"]["sunset"].as<String>();
    
    struct tm tm_sunset;
    strptime(sunset_iso.c_str(), "%Y-%m-%dT%H:%M:%S", &tm_sunset);
    
    // API returns UTC. Parse it, then add local offset to match RTC.
    sunset_epoch = mktime(&tm_sunset) + utcOffset; 
  } else {
    // Offline Fallback
    sunset_epoch = parseTimeStringToEpoch("08:00 PM", false);
  }
  http.end();
  return sunset_epoch;
}

time_t parseTimeStringToEpoch(String timeStr, bool includesDate) {
  struct tm tm_info;
  time_t now;
  time(&now);
  localtime_r(&now, &tm_info); // Load current date/time into struct

  if (includesDate) {
    // Format: dd/mm/yyyy hh:mm AM/PM (e.g. 25/12/2026 08:00 PM)
    strptime(timeStr.c_str(), "%d/%m/%Y %I:%M %p", &tm_info);
  } else {
    // Format: hh:mm AM/PM (e.g. 08:00 PM)
    // Date remains today, only update hour and minute
    strptime(timeStr.c_str(), "%I:%M %p", &tm_info);
  }
  
  return mktime(&tm_info);
}

void goToDeepSleep(long sleepSeconds) {
  if (sleepSeconds < 0) sleepSeconds = 60; // Failsafe
  uint64_t sleepMicroseconds = (uint64_t)sleepSeconds * 1000000ULL;
  esp_sleep_enable_timer_wakeup(sleepMicroseconds);
  Serial.flush();
  esp_deep_sleep_start();
}

void loadPreferences() {
  current_version = prefs.getFloat("version", 0.0);
  hibernate_str = prefs.getString("hibernate", "0");
  use_sunset = prefs.getBool("use_sunset", false);
  on_time_str = prefs.getString("on_time", "08:00 PM");
  duration_hours = prefs.getFloat("duration_hours", 8.0);
  brightness_percent = prefs.getInt("brightness", 100);
  latitude = prefs.getDouble("lat", 0.0);
  longitude = prefs.getDouble("lon", 0.0);
  utcOffset = prefs.getLong("utcOffset", 0);
}

void savePreferences() {
  prefs.putString("hibernate", hibernate_str);
  prefs.putBool("use_sunset", use_sunset);
  prefs.putString("on_time", on_time_str);
  prefs.putFloat("duration_hours", duration_hours);
  prefs.putInt("brightness", brightness_percent);
  prefs.putDouble("lat", latitude);
  prefs.putDouble("lon", longitude);
  prefs.putLong("utcOffset", utcOffset);
}