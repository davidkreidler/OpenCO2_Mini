#include <Arduino.h>
#include <SensirionI2cStcc4.h>
#include <Wire.h>
#include <Preferences.h>
Preferences preferences;

// Configuration
//#define ENABLE_SERIAL_PRINTS
//#define MYAM_LED_COLORS

SensirionI2cStcc4 sensor;
int16_t co2 = 0;
float avgTemperature, temperature = 0.0f;
float avgHumidity, humidity = 0.0f;
uint16_t sensorStatus = 0;
static int64_t lastMeasurementTimeMs = 0;
static unsigned long lastHttp = 0;

#define FIRMWARE_VERSION "v1.7"

#define BUTTON GPIO_NUM_0
#define SCL GPIO_NUM_13
#define SDA GPIO_NUM_12
#define LED GPIO_NUM_6

//  MYAM_LED_COLORS
#define CO2_THRES_DANGER 1600 
#define CO2_THRES_WARN 1000

#include "USB.h"
#include "FirmwareMSC.h"
FirmwareMSC MSC_Update;

#include <Adafruit_NeoPixel.h>
Adafruit_NeoPixel pixels = Adafruit_NeoPixel(1, LED, NEO_GRB + NEO_KHZ800);  // numLEDs, PIN

#include <WiFi.h>
#include <esp_wifi.h>
#include <esp_pm.h>
#include "SensirionUptBleServer.h"
#include "bleServices/SettingsBleService.h"
#include "bleServices/FrcBleService.h"
#include "bleServices/DeviceInformationBleService.h"
using namespace sensirion::upt;

ble_server::NimBLELibraryWrapper lib;
ble_server::SettingsBleService settingsBleService(lib);
ble_server::FrcBleService frcBleService(lib);
ble_server::DeviceInformationBleService deviceInfoService(lib);
ble_server::UptBleServer uptBleServer(lib, core::T_RH_CO2_ALT);
bool frcRequested = false;
int16_t reference_co2_level;

const int port = 9925;
WiFiServer server(port);  // minimal HTTP server for the metrics, WebServer does not fit into the app partition with arduino-esp32 4.0.0
bool wifiGotDisconnected = false;
bool wifiConnectRequested = false;
unsigned long lastReconnectAttempt = 0;

float getTemperatureOffset() {
  return (WiFi.status() == WL_CONNECTED) ? -17.0f : -7.0f;
}

void setLED(uint16_t co2) {
  int red = 0, green = 0, blue = 0;

#ifdef MYAM_LED_COLORS
  if (co2 > CO2_THRES_DANGER) {
    red = 255; green = 0; blue = 0;
  } else if (co2 > CO2_THRES_WARN) {
    red = 255; green = 120; blue = 0; // orange
  } else {
    red = 0; green = 255; blue = 0;
  }
#else
  if (co2 > 2000) {
    red = 216; green = 2; blue = 131; // magenta
  } else {
    red = pow((co2 - 400), 2) / 10000;
    green = -pow((co2 - 400), 2) / 4500 + 255;
    red = constrain(red, 0, 255);
    green = constrain(green, 0, 255);
  }
#endif /*MYAM_LED_COLORS*/

  float ledbrightness = 10.0;
  red = (int)(red * (ledbrightness / 100.0));
  green = (int)(green * (ledbrightness / 100.0));
  blue = (int)(blue * (ledbrightness / 100.0));

  pixels.setPixelColor(0, pixels.Color(red, green, blue));
  pixels.show();
}

void blinkLedRedThenBackToBlue() {
  pixels.setPixelColor(0, pixels.Color(255, 0, 0));
  pixels.show();
  delay(500);
  pixels.setPixelColor(0, pixels.Color(0, 0, 255));
  pixels.show();
}

void blinkLedGreenThenBackToBlue() {
  pixels.setPixelColor(0, pixels.Color(0, 255, 0));
  pixels.show();
  delay(500);
  pixels.setPixelColor(0, pixels.Color(0, 0, 255));
  pixels.show();
}

String GenerateMetrics() {
  String id = "{id=\"Open CO2 Mini\",mac=\"" + WiFi.macAddress() + "\"}";
  String msg;
  msg += "# HELP rco2 CO2 value, in ppm\n# TYPE rco2 gauge\nrco2" + id + String(co2) + "\n";
  msg += "# HELP atmp Temperature, in degrees Celsius\n# TYPE atmp gauge\natmp" + id + String(avgTemperature) + "\n";
  msg += "# HELP rhum Relative humidity, in percent\n# TYPE rhum gauge\nrhum" + id + String(avgHumidity) + "\n";
  return msg;
}
// answers GET / and GET /metrics with the Prometheus metrics, everything else with 404
void handleHttpClient() {
  WiFiClient client = server.accept();
  if (!client) return;
  String request = client.readStringUntil('\n');  // e.g. "GET /metrics HTTP/1.1"
  while (client.connected() && client.readStringUntil('\n').length() > 1) {}  // skip the headers
  bool known = request.startsWith("GET / ") || request.startsWith("GET /metrics ");
  String body = known ? GenerateMetrics() : String("Not found\n");
  client.print(String(known ? "HTTP/1.1 200 OK" : "HTTP/1.1 404 Not Found") +
               "\r\nContent-Type: text/plain\r\nConnection: close\r\nContent-Length: " + body.length() + "\r\n\r\n" + body);
  client.stop();
}

float calculateHumidityOffset(float temperature, float humidity) {
  float T2 = temperature + getTemperatureOffset();
  float m = 17.625f, Tn = 243.21f;
  return humidity * exp(m * Tn * ((temperature - T2) / ((Tn + temperature) * (Tn + T2))));
}

void rainbowMode() {
  for (int j = 0; j < 256; j++) {
    int red = 1, green = 0, blue = 0;

    if (j < 85) {
      red = (j / 85.0f) * 255.0f;
      blue = 255 - red;
    } else if (j < 170) {
      green = ((j - 85) / 85.0f) * 255.0f;
      red = 255 - green;
    } else {
      blue = ((j - 170) / 85.0f) * 255.0f;
      green = 255 - blue;
    }

    pixels.setPixelColor(0, pixels.Color(red, green, blue));
    pixels.show();
    if (j == 255) j = 0;
    if (digitalRead(BUTTON) == 0) return;
    delay(20);
  }
}

void setup() {
  pinMode(BUTTON, INPUT_PULLUP);
#ifdef ENABLE_SERIAL_PRINTS
  Serial.begin(115200);
  //while (!Serial) delay(50);
#endif /* ENABLE_SERIAL_PRINTS */

  pixels.begin();
  // Set LED to blue until measurements start
  pixels.setPixelColor(0, pixels.Color(0, 0, 255));
  pixels.show();

  Wire.begin(SDA, SCL);
  sensor.begin(Wire, STCC4_I2C_ADDR_64);

  uint16_t error;
  // stop potentially previously started measurement
  error = sensor.stopContinuousMeasurement();

#ifdef ENABLE_SERIAL_PRINTS
  char errorMessage[256];
  if (error) {
    Serial.print("Error trying to execute stopContinuousMeasurement(): ");
    errorToString(error, errorMessage, 256);
    Serial.println(errorMessage);
  }

  uint32_t productId;
  uint64_t serialNumber;
  error = sensor.getProductId(productId, serialNumber);
  if (error) {
    Serial.print("Error trying to execute getProductId(): ");
    errorToString(error, errorMessage, 256);
    Serial.println(errorMessage);
  } else {
    Serial.print("Product ID: ");
    Serial.print(productId);
    Serial.print(", Serial Number: ");
    Serial.println(serialNumber);
  }
#endif /* ENABLE_SERIAL_PRINTS */
  delay(100);

  uint16_t testResult = 0;
  error = sensor.performSelfTest(testResult);
  if (error) {
    // Communication error -> Raspberry
    pixels.setPixelColor(0, pixels.Color(227, 11, 93));
    pixels.show();
    esp_light_sleep_start();
  }
  if (testResult) {
    if (testResult & (1 << 0)) {
      // Supply voltage issue -> Magenta
      pixels.setPixelColor(0, pixels.Color(255, 0, 255));
    } else if (testResult & (1 << 4)) {
      // SHT Sensor not connected -> Violet
      pixels.setPixelColor(0, pixels.Color(125, 0, 255));
    } else if (testResult & (1 << 5) || testResult & (1 << 6)) {
      // Memory error -> Cyan
      pixels.setPixelColor(0, pixels.Color(0, 255, 255));
    } else {
      // Unknown/debug bits -> White
      pixels.setPixelColor(0, pixels.Color(255, 255, 255));
    }
    pixels.show();
    esp_light_sleep_start();
  }

  // Perform conditioning to ensure good performance
  error = sensor.performConditioning();
#ifdef ENABLE_SERIAL_PRINTS
  if (error) {
    Serial.print("Error trying to execute performConditioning(): ");
    errorToString(error, errorMessage, 256);
    Serial.println(errorMessage);
  }
#endif /* ENABLE_SERIAL_PRINTS */
  
  // Start Measurement
  error = sensor.startContinuousMeasurement();
#ifdef ENABLE_SERIAL_PRINTS
  if (error) {
    Serial.print("Error trying to execute startContinuousMeasurement(): ");
    errorToString(error, errorMessage, 256);
    Serial.println(errorMessage);
  }

  Serial.println("Waiting for first measurement...");
#endif /* ENABLE_SERIAL_PRINTS */

  preferences.begin("wifiCreds", true);
  String name = preferences.getString("alt-device-name", "OpenCO2 Mini");
  preferences.end();
  settingsBleService.setAltDeviceName(name.c_str());
  settingsBleService.registerWifiChangedCallback(onWifiChanged);
  settingsBleService.registerDeviceNameChangeCallback(nameChangeRequestCallback);
  uptBleServer.registerBleServiceProvider(settingsBleService);

  deviceInfoService.setManufacturerName("davidkreidler");
  deviceInfoService.setModelNumber("OpenCO2 Mini");
  deviceInfoService.setFirmwareRevision(FIRMWARE_VERSION);
  uptBleServer.registerBleServiceProvider(deviceInfoService);

  frcBleService.registerFrcRequestCallback(frcRequestCallback);
  uptBleServer.registerBleServiceProvider(frcBleService);

  uptBleServer.begin();

  WiFi.setHostname("OpenCO2mini");  // hostname when connected to home network
  loadCredentials();
#ifdef ENABLE_SERIAL_PRINTS
  Serial.print("Sensirion GadgetBle Lib initialized with deviceId = ");
  //Serial.println(provider.getDeviceIdString());
#endif /* ENABLE_SERIAL_PRINTS */
  delay(320);
}

void loop() {
  uint16_t error;
  if (millis() - lastMeasurementTimeMs >= 1000) {
    error = sensor.readMeasurement(co2, temperature, humidity, sensorStatus);
    if (error) {
#ifdef ENABLE_SERIAL_PRINTS
      char errorMessage[256];
      Serial.print("Error trying to execute readMeasurement(): ");
      errorToString(error, errorMessage, 256);
      Serial.println(errorMessage);
#endif /* ENABLE_SERIAL_PRINTS */
      delay(500);
      return;
    } else if (co2 == 0) {
#ifdef ENABLE_SERIAL_PRINTS
      Serial.println("Invalid sample detected, skipping.");
#endif /* ENABLE_SERIAL_PRINTS */
      delay(500);
      return;
    } else {
      float correctedTemperature = temperature + getTemperatureOffset();
      float correctedHumidity = calculateHumidityOffset(temperature, humidity);

      if (lastMeasurementTimeMs == 0) {
        avgTemperature = correctedTemperature;
        avgHumidity    = correctedHumidity;
      } else {
        avgTemperature += 0.0327869 * (correctedTemperature - avgTemperature);
        avgHumidity    += 0.0327869 * (correctedHumidity - avgHumidity);
      }
      lastMeasurementTimeMs = millis();

      setLED(co2);
#ifdef ENABLE_SERIAL_PRINTS
      Serial.print("Co2:");
      Serial.print(co2);
      Serial.print("\t");
      Serial.print("Temperature:");
      Serial.print(avgTemperature);
      Serial.print("\t");
      Serial.print("Humidity:");
      Serial.println(avgHumidity);
#endif /* ENABLE_SERIAL_PRINTS */
      if (digitalRead(BUTTON) == 0) {
        MSC_Update.begin();
        USB.begin();
        pixels.setPixelColor(0, pixels.Color(0, 0, 255));
        pixels.show();
        int counter = 0;
        while (digitalRead(BUTTON) == 0) {
          delay(100);
          counter++;
          if (counter == 50) { // Press for 5 sec
            pixels.setPixelColor(0, pixels.Color(255, 255, 255));
            pixels.show();

            preferences.begin("wifiCreds", false);
            preferences.putString("ssid", "");
            preferences.putString("pass", "");
            preferences.putString("alt-device-name", "OpenCO2 Mini");
            preferences.end();

            sensor.stopContinuousMeasurement();
            uint16_t factoryResetResult;
            sensor.performFactoryReset(factoryResetResult);
            ESP.restart();
            //sensor.startContinuousMeasurement();
          }
        }
        rainbowMode();
        setLED(co2);
        MSC_Update.end();
      }

      uptBleServer.writeValueToCurrentSample(co2, core::SignalType::CO2_PARTS_PER_MILLION);
      uptBleServer.writeValueToCurrentSample(avgTemperature, core::SignalType::TEMPERATURE_DEGREES_CELSIUS);
      uptBleServer.writeValueToCurrentSample(avgHumidity, core::SignalType::RELATIVE_HUMIDITY_PERCENTAGE);
      uptBleServer.commitSample();
    }
  }

  if (WiFi.status() == WL_CONNECTED) {
    if (millis() - lastHttp > 1000) {
      handleHttpClient();
      lastHttp = millis();
    }
  } else if (wifiConnectRequested) {
    wifiConnectRequested = false;
    loadCredentials();
  } else if (wifiGotDisconnected){
    unsigned long now = millis();
    if (now - lastReconnectAttempt >= 15000) {
      lastReconnectAttempt = now;
      WiFi.reconnect();
    }
  }
  delay(150); 
  // Android bad: 60 good: 80
  // iOS sometimes bad: 80 good: 90
  // iOS 27: bad 130 goood: 150

  if (uptBleServer.hasConnectedDevices() || WiFi.status() == WL_CONNECTED){
    uptBleServer.handleDownload();
    handleFrcRequest();
    delay(500);
  } else {
#ifdef ENABLE_SERIAL_PRINTS
  delay(1003);
#else  /* NOT ENABLE_SERIAL_PRINTS */
  esp_sleep_enable_timer_wakeup(1985 * 1000);  // 985*1000
  esp_light_sleep_start();
#endif /* ENABLE_SERIAL_PRINTS */
  }
}

void onWifiChanged(const std::string &ssid, const std::string &pass) {
  preferences.begin("wifiCreds", false);
  preferences.putString("ssid", ssid.c_str());
  preferences.putString("pass", pass.c_str());
  preferences.end();
  wifiConnectRequested = true;

#ifdef ENABLE_SERIAL_PRINTS
  Serial.print("onWifiChanged added: ");
  Serial.print(ssid.c_str());
  Serial.print(" pass: ");
  Serial.println(pass.c_str());
#endif
}

void WiFiStationDisconnected(WiFiEvent_t event, WiFiEventInfo_t info) {
  wifiGotDisconnected = true;
}
void WiFiStationConnected(WiFiEvent_t event, WiFiEventInfo_t info) {
    wifiGotDisconnected = false;
}
void loadCredentials() {
  preferences.begin("wifiCreds", true);
  String ssid = preferences.getString("ssid", "");
  String pass = preferences.getString("pass", "");
  preferences.end();

  if (ssid == "") return;
#ifdef ENABLE_SERIAL_PRINTS
  Serial.print("loadCredentials ssid: ");
  Serial.print(ssid);
  Serial.print(" pass: ");
  Serial.println(pass);
#endif
  WiFi.onEvent(WiFiStationConnected,    ARDUINO_EVENT_WIFI_STA_CONNECTED);
  WiFi.onEvent(WiFiStationDisconnected, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  server.stop();  // close the socket before WIFI_OFF destroys the netif (arduino-esp32 4.0.0), harmless if not started yet
  WiFi.disconnect(true, true);
  delay(200);

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  //esp_wifi_stop(); // BAD

  esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW20);
  //esp_wifi_set_max_tx_power(28); //test removal
  //delay(100); //todo remove

  wifi_config_t wifi_config;
  esp_wifi_get_config(WIFI_IF_STA, &wifi_config);
  wifi_config.sta.listen_interval = 10;
  esp_wifi_set_config(WIFI_IF_STA, &wifi_config);

  esp_pm_config_t pm_config = {
      .max_freq_mhz = 80,
      .min_freq_mhz = 10,
      .light_sleep_enable = true
  };
  esp_pm_configure(&pm_config);

  WiFi.begin(ssid, pass);
  esp_wifi_set_ps(WIFI_PS_MAX_MODEM);
  WiFi.setSleep(true); 
  server.begin();
}

void nameChangeRequestCallback(const std::string &newName) {
  preferences.begin("wifiCreds", false);
  preferences.putString("alt-device-name", newName.c_str());
  preferences.end();
}

void frcRequestCallback(const uint16_t u_reference_co2_level) {
  frcRequested = true;
  reference_co2_level = (int16_t)(u_reference_co2_level & 0x7FFF);
#ifdef ENABLE_SERIAL_PRINTS
  Serial.print("FRC Request received with referenceCo2Level = ");
  Serial.println(reference_co2_level);
#endif
}

void handleFrcRequest() {
  if(!frcRequested) return;
  // Set LED to blue for user feedback
  pixels.setPixelColor(0, pixels.Color(0, 0, 255));
  pixels.show();

  #ifdef ENABLE_SERIAL_PRINTS
  char errorMessage[256];
  Serial.print("Performing FRC with CO2 reference level [ppm]: ");
  Serial.println(reference_co2_level);
  #endif
  int16_t frcCorrection;
  uint16_t error = 0;

  // FRC can only be performed when no measurement is running
  error = sensor.stopContinuousMeasurement();
  if(error) {
    #ifdef ENABLE_SERIAL_PRINTS
    Serial.print("Error trying to execute stopContinuousMeasurement(): ");
    errorToString(error, errorMessage, 256);
    Serial.println(errorMessage);
    Serial.println("FRC could not be performed.");
    #endif
    blinkLedRedThenBackToBlue();
    frcRequested = false;
    return;
  }
  // Successfully stopped measurement
  blinkLedGreenThenBackToBlue();

  error = sensor.performForcedRecalibration(reference_co2_level, frcCorrection);
  
  if(error) {
    #ifdef ENABLE_SERIAL_PRINTS
    Serial.print("Error trying to execute perform_forced_recalibration(): ");
    errorToString(error, errorMessage, 256);
    Serial.println(errorMessage);
    #endif
    blinkLedRedThenBackToBlue();
  } else {
    #ifdef ENABLE_SERIAL_PRINTS
    Serial.print("FRC performed successfully. Correction value is now at: ");
    Serial.println(frcCorrection);
    #endif
    blinkLedGreenThenBackToBlue();
    delay(300);
  }
  
  frcRequested = false;

  error = sensor.startContinuousMeasurement();
  if (error) {
      #ifdef ENABLE_SERIAL_PRINTS
      Serial.print("Error trying to execute startContinuousMeasurement(): ");
      errorToString(error, errorMessage, 256);
      Serial.println(errorMessage);
      #endif
      blinkLedRedThenBackToBlue();
  }else{
    blinkLedGreenThenBackToBlue();
  }
  
  delay(5000);
}