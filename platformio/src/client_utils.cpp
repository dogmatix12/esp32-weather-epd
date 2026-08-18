/* Client side utilities for esp32-weather-epd.
 * Copyright (C) 2022-2024  Luke Marzen
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

// built-in C++ libraries
#include <cstring>
#include <vector>

// arduino/esp32 libraries
#include <Arduino.h>
#include <esp_sntp.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <SPI.h>
#include <time.h>
#include <WiFi.h>
#include <cstdlib>

// additional libraries
#include <Adafruit_BusIO_Register.h>
#include <ArduinoJson.h>

// header files
#include "_locale.h"
#include "api_response.h"
#include "aqi.h"
#include "client_utils.h"
#include "config.h"
#include "display_utils.h"
#include "renderer.h"
#ifndef USE_HTTP
  #include <WiFiClientSecure.h>
#endif
#if WIFI_CONFIG_PORTAL
  #include <WiFiManager.h>
#endif

#ifdef USE_HTTP
  static const uint16_t OWM_PORT = 80;
#else
  static const uint16_t OWM_PORT = 443;
#endif

static String g_city = CITY_STRING;
static String g_lat = LAT;
static String g_lon = LON;

void loadStationLocation()
{
  Preferences prefs;
  prefs.begin(NVS_NAMESPACE, true);
  const String city = prefs.getString("city", CITY_STRING);
  const String lat = prefs.getString("lat", LAT);
  const String lon = prefs.getString("lon", LON);
  prefs.end();
  if (city.length() > 0)
  {
    g_city = city;
  }
  if (lat.length() > 0)
  {
    g_lat = lat;
  }
  if (lon.length() > 0)
  {
    g_lon = lon;
  }
}

const String &stationCity() { return g_city; }
const String &stationLat() { return g_lat; }
const String &stationLon() { return g_lon; }

#if WIFI_CONFIG_PORTAL
static bool validCoord(const char *s, float minv, float maxv)
{
  if (s == nullptr || s[0] == '\0')
  {
    return false;
  }
  char *end = nullptr;
  const float v = strtof(s, &end);
  return end != s && *end == '\0' && v >= minv && v <= maxv;
}

static void saveStationLocation(const char *city, const char *lat,
                                const char *lon)
{
  if (city == nullptr || city[0] == '\0' || !validCoord(lat, -90.f, 90.f)
      || !validCoord(lon, -180.f, 180.f))
  {
    Serial.println("Ignoring invalid location from portal");
    return;
  }
  g_city = city;
  g_lat = lat;
  g_lon = lon;
  Preferences prefs;
  prefs.begin(NVS_NAMESPACE, false);
  prefs.putString("city", g_city);
  prefs.putString("lat", g_lat);
  prefs.putString("lon", g_lon);
  prefs.end();
  Serial.println("Location: " + g_city + " (" + g_lat + ", " + g_lon + ")");
}

static String setupApName()
{
  String hostname = "EINK_";
  hostname += WiFi.macAddress();
  hostname.remove(6, 9);
  hostname.replace(":", "");
  return hostname;
}
#endif

/* Connect to a specific access point.
 * Takes SSID, password, and int parameter to store WiFi RSSI.
 *
 * Returns WiFi status.
 */
static wl_status_t connectWiFiSta(const char *ssid, const char *password,
                                  int &wifiRSSI)
{
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  delay(100);

  wl_status_t connection_status = WL_DISCONNECTED;
  for (int attempt = 1; attempt <= 3; ++attempt)
  {
    Serial.printf("%s '%s' (%d/3)", TXT_CONNECTING_TO, ssid, attempt);
    WiFi.disconnect(false, false);
    delay(100);
    WiFi.begin(ssid, password);

    unsigned long timeout = millis() + WIFI_TIMEOUT;
    connection_status = WiFi.status();
    while ((connection_status != WL_CONNECTED) && (millis() < timeout))
    {
      Serial.print(".");
      delay(50);
      connection_status = WiFi.status();
    }
    Serial.println();
    if (connection_status == WL_CONNECTED)
    {
      break;
    }
    Serial.printf("%s '%s'\n", TXT_COULD_NOT_CONNECT_TO, ssid);
  }

  if (connection_status == WL_CONNECTED)
  {
    wifiRSSI = WiFi.RSSI();
    Serial.println("IP: " + WiFi.localIP().toString());
  }
  return connection_status;
} // connectWiFiSta

#if WIFI_CONFIG_PORTAL
static bool wifiSsidConfigured()
{
  return WIFI_SSID[0] != '\0' && strcmp(WIFI_SSID, "ssid") != 0;
}

static void onWifiConfigPortal(WiFiManager *wm)
{
  const String apSsid = wm->getConfigPortalSSID();
  String apIp = WiFi.softAPIP().toString();
  if (apIp == "0.0.0.0")
  {
    apIp = "192.168.4.1";
  }
  const String qr = "WIFI:T:nopass;S:" + apSsid + ";;";
  Serial.println("WiFi config portal SSID: " + apSsid);
  initDisplay();
  do
  {
    drawWifiSetup(apSsid, apIp, qr);
  } while (display.nextPage());
  powerOffDisplay();
}
#endif

/* Power-on and connect WiFi.
 * Takes int parameter to store WiFi RSSI, or “Received Signal Strength
 * Indicator"
 *
 * Returns WiFi status.
 */
wl_status_t startWiFi(int &wifiRSSI)
{
#if WIFI_CONFIG_PORTAL
  loadStationLocation();
  static char cityBuf[33];
  static char latBuf[17];
  static char lonBuf[17];
  strncpy(cityBuf, g_city.c_str(), sizeof(cityBuf) - 1);
  strncpy(latBuf, g_lat.c_str(), sizeof(latBuf) - 1);
  strncpy(lonBuf, g_lon.c_str(), sizeof(lonBuf) - 1);
  cityBuf[sizeof(cityBuf) - 1] = '\0';
  latBuf[sizeof(latBuf) - 1] = '\0';
  lonBuf[sizeof(lonBuf) - 1] = '\0';

  WiFiManager wm;
  WiFiManagerParameter p_city("city", "City", cityBuf, sizeof(cityBuf) - 1);
  WiFiManagerParameter p_lat("lat", "Latitude", latBuf, sizeof(latBuf) - 1);
  WiFiManagerParameter p_lon("lon", "Longitude", lonBuf, sizeof(lonBuf) - 1);
  wm.addParameter(&p_city);
  wm.addParameter(&p_lat);
  wm.addParameter(&p_lon);
  wm.setConfigPortalTimeout(WIFI_CONFIG_PORTAL_TIMEOUT);
  wm.setConnectTimeout(WIFI_TIMEOUT / 1000);
  wm.setConnectRetries(5);
  wm.setWiFiAutoReconnect(true);
  wm.setAPCallback(onWifiConfigPortal);
  const String apName = setupApName();

#if FORCE_WIFI_CONFIG_PORTAL
  wm.startConfigPortal(apName.c_str());
#else
  if (wifiSsidConfigured())
  {
    const wl_status_t st = connectWiFiSta(WIFI_SSID, WIFI_PASSWORD, wifiRSSI);
    if (st == WL_CONNECTED)
    {
      return st;
    }
  }
  wm.autoConnect(apName.c_str());
#endif
  saveStationLocation(p_city.getValue(), p_lat.getValue(), p_lon.getValue());
  if (WiFi.status() == WL_CONNECTED)
  {
    wifiRSSI = WiFi.RSSI();
    Serial.println("IP: " + WiFi.localIP().toString());
    return WL_CONNECTED;
  }
  return WL_CONNECT_FAILED;
#else
  return connectWiFiSta(WIFI_SSID, WIFI_PASSWORD, wifiRSSI);
#endif
} // startWiFi

/* Disconnect and power-off WiFi.
 */
void killWiFi()
{
  WiFi.disconnect(false, false);
  WiFi.mode(WIFI_OFF);
} // killWiFi

/* Prints the local time to serial monitor.
 *
 * Returns true if getting local time was a success, otherwise false.
 */
bool printLocalTime(tm *timeInfo)
{
  int attempts = 0;
  while (!getLocalTime(timeInfo) && attempts++ < 3)
  {
    Serial.println(TXT_FAILED_TO_GET_TIME);
    return false;
  }
  Serial.println(timeInfo, "%A, %B %d, %Y %H:%M:%S");
  return true;
} // printLocalTime

/* Waits for NTP server time sync, adjusted for the time zone specified in
 * config.cpp.
 *
 * Returns true if time was set successfully, otherwise false.
 *
 * Note: Must be connected to WiFi to get time from NTP server.
 */
bool waitForSNTPSync(tm *timeInfo)
{
  // Wait for SNTP synchronization to complete
  unsigned long timeout = millis() + NTP_TIMEOUT;
  if ((sntp_get_sync_status() == SNTP_SYNC_STATUS_RESET)
      && (millis() < timeout))
  {
    Serial.print(TXT_WAITING_FOR_SNTP);
    delay(100); // ms
    while ((sntp_get_sync_status() == SNTP_SYNC_STATUS_RESET)
        && (millis() < timeout))
    {
      Serial.print(".");
      delay(100); // ms
    }
    Serial.println();
  }
  return printLocalTime(timeInfo);
} // waitForSNTPSync

/* Perform an HTTP GET request to OpenWeatherMap's "One Call" API
 * If data is received, it will be parsed and stored in the global variable
 * owm_onecall.
 *
 * Returns the HTTP Status Code.
 */
int getOWMonecall(WiFiClientImpl &client, owm_resp_onecall_t &r)
{
  int attempts = 0;
  bool rxSuccess = false;
  DeserializationError jsonErr = {};
  String uri = "/data/" + OWM_ONECALL_VERSION
               + "/onecall?lat=" + stationLat() + "&lon=" + stationLon()
               + "&lang=" + OWM_LANG
               + "&units=standard&exclude=minutely";
#if !DISPLAY_ALERTS
  // exclude alerts
  uri += ",alerts";
#endif

  // This string is printed to terminal to help with debugging. The API key is
  // censored to reduce the risk of users exposing their key.
  String sanitizedUri = OWM_ENDPOINT + uri + "&appid={API key}";

  uri += "&appid=" + OWM_APIKEY;

  Serial.print(TXT_ATTEMPTING_HTTP_REQ);
  Serial.println(": " + sanitizedUri);
  int httpResponse = 0;
  while (!rxSuccess && attempts < 3)
  {
    wl_status_t connection_status = WiFi.status();
    if (connection_status != WL_CONNECTED)
    {
      // -512 offset distinguishes these errors from httpClient errors
      return -512 - static_cast<int>(connection_status);
    }

    HTTPClient http;
    http.setConnectTimeout(HTTP_CLIENT_TCP_TIMEOUT); // default 5000ms
    http.setTimeout(HTTP_CLIENT_TCP_TIMEOUT); // default 5000ms
    http.begin(client, OWM_ENDPOINT, OWM_PORT, uri);
    httpResponse = http.GET();
    if (httpResponse == HTTP_CODE_OK)
    {
      jsonErr = deserializeOneCall(http.getStream(), r);
      if (jsonErr)
      {
        // -256 offset distinguishes these errors from httpClient errors
        httpResponse = -256 - static_cast<int>(jsonErr.code());
      }
      rxSuccess = !jsonErr;
    }
    client.stop();
    http.end();
    Serial.println("  " + String(httpResponse, DEC) + " "
                   + getHttpResponsePhrase(httpResponse));
    ++attempts;
  }

  return httpResponse;
} // getOWMonecall

/* Perform an HTTP GET request to OpenWeatherMap's "Air Pollution" API
 * If data is received, it will be parsed and stored in the global variable
 * owm_air_pollution.
 *
 * Returns the HTTP Status Code.
 */
int getOWMairpollution(WiFiClientImpl &client, owm_resp_air_pollution_t &r)
{
  int attempts = 0;
  bool rxSuccess = false;
  DeserializationError jsonErr = {};

  // set start and end to appropriate values so that the last 24 hours of air
  // pollution history is returned. Unix, UTC.
  time_t now;
  int64_t end = time(&now);
  // minus 1 is important here, otherwise we could get an extra hour of history
  int64_t start = end - ((3600 * OWM_NUM_AIR_POLLUTION) - 1);
  char endStr[22];
  char startStr[22];
  sprintf(endStr, "%lld", end);
  sprintf(startStr, "%lld", start);
  String uri = "/data/2.5/air_pollution/history?lat=" + stationLat()
               + "&lon=" + stationLon()
               + "&start=" + startStr + "&end=" + endStr
               + "&appid=" + OWM_APIKEY;
  // This string is printed to terminal to help with debugging. The API key is
  // censored to reduce the risk of users exposing their key.
  String sanitizedUri = OWM_ENDPOINT +
               "/data/2.5/air_pollution/history?lat=" + stationLat()
               + "&lon=" + stationLon()
               + "&start=" + startStr + "&end=" + endStr
               + "&appid={API key}";

  Serial.print(TXT_ATTEMPTING_HTTP_REQ);
  Serial.println(": " + sanitizedUri);
  int httpResponse = 0;
  while (!rxSuccess && attempts < 3)
  {
    wl_status_t connection_status = WiFi.status();
    if (connection_status != WL_CONNECTED)
    {
      // -512 offset distinguishes these errors from httpClient errors
      return -512 - static_cast<int>(connection_status);
    }

    HTTPClient http;
    http.setConnectTimeout(HTTP_CLIENT_TCP_TIMEOUT); // default 5000ms
    http.setTimeout(HTTP_CLIENT_TCP_TIMEOUT); // default 5000ms
    http.begin(client, OWM_ENDPOINT, OWM_PORT, uri);
    httpResponse = http.GET();
    if (httpResponse == HTTP_CODE_OK)
    {
      jsonErr = deserializeAirQuality(http.getStream(), r);
      if (jsonErr)
      {
        // -256 offset to distinguishes these errors from httpClient errors
        httpResponse = -256 - static_cast<int>(jsonErr.code());
      }
      rxSuccess = !jsonErr;
    }
    client.stop();
    http.end();
    Serial.println("  " + String(httpResponse, DEC) + " "
                   + getHttpResponsePhrase(httpResponse));
    ++attempts;
  }

  return httpResponse;
} // getOWMairpollution

/* Prints debug information about heap usage.
 */
void printHeapUsage() {
  Serial.println("[debug] Heap Size       : "
                 + String(ESP.getHeapSize()) + " B");
  Serial.println("[debug] Available Heap  : "
                 + String(ESP.getFreeHeap()) + " B");
  Serial.println("[debug] Min Free Heap   : "
                 + String(ESP.getMinFreeHeap()) + " B");
  Serial.println("[debug] Max Allocatable : "
                 + String(ESP.getMaxAllocHeap()) + " B");
  return;
}

