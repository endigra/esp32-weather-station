#include <Arduino.h>
#include <WiFi.h>
#include <time.h>
#include <Preferences.h>
#include <DHT.h>
#include <math.h>
#include <string.h>
#include "weather_model.h"

#define DHTPIN 21
#define DHTTYPE DHT11

const char* WIFI_SSID = "2213";
const char* WIFI_PASSWORD = "milkspent";
const char* TIMEZONE = "CST6CDT,M3.2.0/2,M11.1.0/2";

const uint32_t INTERVAL_SECONDS = 3600;
const uint32_t MAGIC = 0x57454131;
const int MAX_SAMPLES = 25;

DHT dht(DHTPIN, DHTTYPE);
Preferences preferences;

struct WeatherSample {
  uint32_t timeSlot;
  float temperature;
  float humidity;
};

struct WeatherHistory {
  uint32_t magic;
  uint32_t interval;
  uint32_t count;
  WeatherSample samples[MAX_SAMPLES];
};

WeatherHistory history = {};

void loadHistory() {
  if (preferences.getBytesLength("history") == sizeof(history)) {
    preferences.getBytes("history", &history, sizeof(history));
  }

  if (history.magic != MAGIC ||
      history.interval != INTERVAL_SECONDS ||
      history.count > MAX_SAMPLES) {
    memset(&history, 0, sizeof(history));
    history.magic = MAGIC;
    history.interval = INTERVAL_SECONDS;
  }

  Serial.printf("Stored measurements: %u/%d\n", history.count, MAX_SAMPLES);
}

bool saveReading(uint32_t slot, float temperature, float humidity) {
  if (history.count == MAX_SAMPLES) {
    for (int i = 1; i < MAX_SAMPLES; i++) {
      history.samples[i - 1] = history.samples[i];
    }
    history.count--;
  }

  WeatherSample sample = {slot, temperature, humidity};
  history.samples[history.count++] = sample;

  size_t saved = preferences.putBytes("history", &history, sizeof(history));
  if (saved != sizeof(history)) {
    Serial.println("Flash save failed!");
    return false;
  }

  Serial.println("Reading saved to flash.");
  return true;
}

bool hasConsecutiveHistory(uint32_t currentSlot) {
  if (history.count != MAX_SAMPLES) {
    return false;
  }

  for (int i = 0; i < MAX_SAMPLES; i++) {
    uint32_t expectedSlot = currentSlot - (MAX_SAMPLES - 1 - i);
    if (history.samples[i].timeSlot != expectedSlot) {
      return false;
    }
  }

  return true;
}

float relu(float value) {
  return value > 0.0f ? value : 0.0f;
}

void predictWeather(const float input[11], float output[4]) {
  float normalized[11];
  float hidden1[32];
  float hidden2[16];

  for (int i = 0; i < 11; i++) {
    normalized[i] = (input[i] - input_mean[i]) / input_scale[i];
  }

  for (int j = 0; j < 32; j++) {
    float sum = biases_0[j];
    for (int i = 0; i < 11; i++) {
      sum += normalized[i] * weights_0[i][j];
    }
    hidden1[j] = relu(sum);
  }

  for (int j = 0; j < 16; j++) {
    float sum = biases_1[j];
    for (int i = 0; i < 32; i++) {
      sum += hidden1[i] * weights_1[i][j];
    }
    hidden2[j] = relu(sum);
  }

  for (int j = 0; j < 4; j++) {
    float sum = biases_2[j];
    for (int i = 0; i < 16; i++) {
      sum += hidden2[i] * weights_2[i][j];
    }
    output[j] = sum;
  }
}

void forecastIfReady(time_t now, uint32_t currentSlot) {
  if (!hasConsecutiveHistory(currentSlot)) {
    Serial.printf("AI waiting for 25 consecutive hourly readings (%u stored).\n", history.count);
    return;
  }

  struct tm localTime;
  localtime_r(&now, &localTime);

  const int newest = MAX_SAMPLES - 1;
  float input[11] = {
    history.samples[newest].temperature,
    history.samples[newest].humidity,
    history.samples[newest - 1].temperature,
    history.samples[newest - 3].temperature,
    history.samples[newest - 6].temperature,
    history.samples[newest - 24].temperature,
    history.samples[newest - 1].humidity,
    history.samples[newest - 3].humidity,
    history.samples[newest - 6].humidity,
    float(localTime.tm_hour),
    float(localTime.tm_yday + 1)
  };

  float forecast[4];
  predictWeather(input, forecast);

  const int horizons[4] = {1, 6, 12, 24};
  Serial.println("AI temperature forecast:");
  for (int i = 0; i < 4; i++) {
    Serial.printf("+%dh: %.2f C\n", horizons[i], forecast[i]);
  }
}

void setup() {
  Serial.begin(115200);
  delay(1500);
  Serial.println("\nESP32-U WEATHER AI");

  dht.begin();

  if (!preferences.begin("weather", false)) {
    Serial.println("Flash storage initialization failed!");
    while (true) delay(1000);
  }
  loadHistory();

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Connecting to Wi-Fi");
  unsigned long started = millis();

  while (WiFi.status() != WL_CONNECTED && millis() - started < 20000) {
    delay(500);
    Serial.print(".");
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\nWi-Fi connected!");
    configTzTime(TIMEZONE, "time.google.com", "pool.ntp.org", "time.cloudflare.com");

    struct tm timeinfo;
    bool timeReady = false;
    for (int attempt = 1; attempt <= 20; attempt++) {
      if (getLocalTime(&timeinfo, 2000)) {
        timeReady = true;
        break;
      }
      Serial.printf("NTP attempt %d failed\n", attempt);
    }

    if (timeReady) {
      Serial.println("Clock synchronized!");
    } else {
      Serial.println("Clock synchronization pending.");
    }
  } else {
    Serial.println("\nWi-Fi connection failed. Clock may be unavailable.");
  }
}

void loop() {
  static unsigned long lastCheck = 0;
  if (millis() - lastCheck < 5000) return;
  lastCheck = millis();

  time_t now = time(nullptr);
  if (now < 1735689600) {
    Serial.println("Waiting for valid time...");
    return;
  }

  uint32_t currentSlot = uint32_t(now / INTERVAL_SECONDS);
  if (history.count > 0) {
    uint32_t latestSlot = history.samples[history.count - 1].timeSlot;
    if (currentSlot <= latestSlot) {
      if (currentSlot < latestSlot) {
        Serial.println("Clock is earlier than the latest saved reading; skipping.");
      }
      return;
    }
  }

  float temperature = dht.readTemperature();
  float humidity = dht.readHumidity();
  if (isnan(temperature) || isnan(humidity)) {
    Serial.println("Sensor read failed!");
    return;
  }

  struct tm localTime;
  localtime_r(&now, &localTime);
  char timestamp[32];
  strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S", &localTime);

  Serial.println("--------------------------");
  Serial.printf("Time: %s\n", timestamp);
  Serial.printf("Temperature: %.2f C\n", temperature);
  Serial.printf("Humidity: %.2f %%\n", humidity);

  if (saveReading(currentSlot, temperature, humidity)) {
    Serial.printf("History: %u/%d measurements\n", history.count, MAX_SAMPLES);
    forecastIfReady(now, currentSlot);
  }
}
