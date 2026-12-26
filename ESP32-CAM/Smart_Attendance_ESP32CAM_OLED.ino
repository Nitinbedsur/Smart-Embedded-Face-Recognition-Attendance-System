#include "esp_camera.h"
#include <WiFi.h>
#include "esp_http_server.h"
#include <string.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <WiFiUdp.h>
#include <lwip/sockets.h>
#include <lwip/tcp.h>
// ---------------- Wi-Fi ----------------
const char* ssid = "ESP32_TEST";
const char* password = "esp32test";

unsigned long lastWiFiRetry = 0;
unsigned long wifiDisconnectedSince = 0;
const unsigned long WIFI_RETRY_INTERVAL = 10000UL;       // retry every 10 s
const unsigned long WIFI_RESTART_TIMEOUT = 180000UL;    // restart after 3 min offline
bool wasWiFiConnected = false;

// ---------------- UDP buzzer ----------------
WiFiUDP udp;
const unsigned int buzzerPort = 4210;

// ---------------- PIR ----------------
#define PIR_PIN 13

// ---------------- OLED ----------------
#define OLED_SDA 14
#define OLED_SCL 15
#define OLED_WIDTH 128
#define OLED_HEIGHT 64
#define OLED_RESET -1
#define OLED_ADDRESS 0x3C

Adafruit_SSD1306 oled(OLED_WIDTH, OLED_HEIGHT, &Wire, OLED_RESET);
bool oledReady = false;

// ---------------- Python attendance results ----------------
String recognizedNames[20];
int recognizedCount = 0;
int unknownCount = 0;
int totalFaceCount = 0;
bool attendanceDataReceived = false;
bool attendanceDisplayDirty = false;
int lastOLEDPage = -1;
unsigned long lastAttendanceDisplayCheck = 0;
const unsigned long OLED_PAGE_INTERVAL_MS = 3000UL;


// ---------------- AI Thinker ESP32-CAM pins ----------------
#define PWDN_GPIO_NUM     32
#define RESET_GPIO_NUM    -1
#define XCLK_GPIO_NUM      0
#define SIOD_GPIO_NUM     26
#define SIOC_GPIO_NUM     27
#define Y9_GPIO_NUM       35
#define Y8_GPIO_NUM       34
#define Y7_GPIO_NUM       39
#define Y6_GPIO_NUM       36
#define Y5_GPIO_NUM       21
#define Y4_GPIO_NUM       19
#define Y3_GPIO_NUM       18
#define Y2_GPIO_NUM        5
#define VSYNC_GPIO_NUM    25
#define HREF_GPIO_NUM     23
#define PCLK_GPIO_NUM     22

// ---------------- Camera and HTTP servers ----------------
httpd_handle_t captureServer = NULL;
httpd_handle_t streamServer = NULL;
bool cameraReady = false;
bool serversStarted = false;
unsigned long disconnectedServerStopAt = 0;

// Stream target: about 10 FPS (stability-oriented)
const uint32_t STREAM_FRAME_DELAY_MS = 100;

// ---------------- OLED display ----------------
void oledShow(const String& line1,
              const String& line2 = "",
              const String& line3 = "",
              const String& line4 = "") {
  if (!oledReady) return;

  oled.clearDisplay();
  oled.setTextColor(SSD1306_WHITE);
  oled.setTextSize(1);
  oled.setCursor(0, 0);

  oled.println("SMART ATTENDANCE");
  oled.println("----------------");
  oled.println(line1);
  if (line2.length()) oled.println(line2);
  if (line3.length()) oled.println(line3);
  if (line4.length()) oled.println(line4);
  oled.display();
}

void initializeOLED() {
  Wire.begin(OLED_SDA, OLED_SCL);

  if (!oled.begin(SSD1306_SWITCHCAPVCC, OLED_ADDRESS)) {
    Serial.println("[OLED] Initialization failed.");
    return;
  }

  oledReady = true;
  oledShow("Starting system...");
  Serial.println("[OLED] Initialized.");
}


// Display only enrolled/recognized names. Unknown faces are shown as a count.
void updateAttendanceOLED() {
  if (!oledReady || !attendanceDataReceived) return;
  if (millis() - lastAttendanceDisplayCheck < 200UL) return;
  lastAttendanceDisplayCheck = millis();

  int pageCount = (recognizedCount > 0) ? (recognizedCount + 2) / 3 : 1;
  int page = (int)((millis() / OLED_PAGE_INTERVAL_MS) % pageCount);

  if (!attendanceDisplayDirty && page == lastOLEDPage) return;

  oled.clearDisplay();
  oled.setTextColor(SSD1306_WHITE);
  oled.setTextSize(1);
  oled.setCursor(0, 0);
  oled.println("SMART AI ATTENDANCE");
  oled.println("-------------------");

  if (totalFaceCount == 0) {
    oled.println("Waiting for faces");
    oled.println();
  } else if (recognizedCount == 0) {
    oled.println("No enrolled faces");
    oled.println();
  } else {
    oled.print("Recognized ");
    oled.print(page + 1);
    oled.print("/");
    oled.println(pageCount);

    int startIndex = page * 3;
    int endIndex = min(startIndex + 3, recognizedCount);
    for (int i = startIndex; i < endIndex; i++) {
      oled.print("- ");
      oled.println(recognizedNames[i]);
    }
  }

  oled.print("Unknown: ");
  oled.println(unknownCount);
  oled.print("Total faces: ");
  oled.println(totalFaceCount);
  oled.display();

  lastOLEDPage = page;
  attendanceDisplayDirty = false;
}

// Python sends plain text: NAME1|NAME2\nUNKNOWN_COUNT\nTOTAL_COUNT
static esp_err_t attendanceHandler(httpd_req_t* req) {
  if (req->content_len <= 0 || req->content_len > 500) {
    httpd_resp_set_status(req, "400 Bad Request");
    return httpd_resp_sendstr(req, "Invalid attendance payload");
  }

  char body[501];
  int received = 0;
  while (received < req->content_len) {
    int count = httpd_req_recv(req, body + received, req->content_len - received);
    if (count <= 0) {
      httpd_resp_set_status(req, "400 Bad Request");
      return httpd_resp_sendstr(req, "Incomplete attendance payload");
    }
    received += count;
  }
  body[received] = '\0';

  String payload(body);
  int firstNewline = payload.indexOf('\n');
  int secondNewline = (firstNewline >= 0) ? payload.indexOf('\n', firstNewline + 1) : -1;
  if (firstNewline < 0 || secondNewline < 0) {
    httpd_resp_set_status(req, "400 Bad Request");
    return httpd_resp_sendstr(req, "Expected three lines");
  }

  String namesLine = payload.substring(0, firstNewline);
  int newUnknownCount = payload.substring(firstNewline + 1, secondNewline).toInt();
  int newTotalCount = payload.substring(secondNewline + 1).toInt();

  recognizedCount = 0;
  int start = 0;
  while (start < namesLine.length() && recognizedCount < 20) {
    int separator = namesLine.indexOf('|', start);
    String name = (separator < 0) ? namesLine.substring(start)
                                  : namesLine.substring(start, separator);
    name.trim();
    if (name.length() > 0) {
      name.replace("\r", "");
      recognizedNames[recognizedCount++] = name.substring(0, 20);
    }
    if (separator < 0) break;
    start = separator + 1;
  }

  unknownCount = max(0, newUnknownCount);
  totalFaceCount = max(0, newTotalCount);
  attendanceDataReceived = true;
  attendanceDisplayDirty = true;

  Serial.printf("[OLED] Attendance update: recognized=%d, unknown=%d, total=%d\n",
                recognizedCount, unknownCount, totalFaceCount);
  httpd_resp_set_type(req, "text/plain");
  return httpd_resp_sendstr(req, "OK");
}

// ---------------- Wi-Fi event diagnostics ----------------
void onWiFiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
  switch (event) {
    case ARDUINO_EVENT_WIFI_STA_CONNECTED:
      Serial.println("[WiFi] Associated with access point.");
      break;

    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      Serial.print("[WiFi] IP address: ");
      Serial.println(WiFi.localIP());
      Serial.printf("[WiFi] RSSI: %d dBm\n", WiFi.RSSI());
      break;

    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
      Serial.printf("[WiFi] Disconnected. Reason code: %d\n",
                    info.wifi_sta_disconnected.reason);
      break;

    default:
      break;
  }
}

// ---------------- Initialize camera ----------------
bool initializeCamera() {
  camera_config_t config = {};

  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;

  config.pin_d0 = Y2_GPIO_NUM;
  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;
  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;
  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;
  config.pin_d7 = Y9_GPIO_NUM;

  config.pin_xclk = XCLK_GPIO_NUM;
  config.pin_pclk = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;

  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;

 
  if (psramFound()) {
  Serial.println("[Camera] PSRAM detected.");

  config.frame_size = FRAMESIZE_QVGA;
  config.jpeg_quality = 20;
  config.fb_count = 2;
  config.fb_location = CAMERA_FB_IN_PSRAM;
  config.grab_mode = CAMERA_GRAB_LATEST;

} else {
  Serial.println("[Camera] WARNING: PSRAM not detected.");

  config.frame_size = FRAMESIZE_QVGA;
  config.jpeg_quality = 20;
  config.fb_count = 1;
  config.fb_location = CAMERA_FB_IN_DRAM;
  config.grab_mode = CAMERA_GRAB_WHEN_EMPTY;
}

  esp_err_t err = esp_camera_init(&config);

  if (err != ESP_OK) {
    Serial.printf("[Camera] Initialization failed: 0x%x\n", err);
    return false;
  }

  Serial.println("[Camera] Initialization successful.");
  return true;
}


// ---------------- Snapshot endpoint ----------------

// TCP socket optimization helper

static void optimizeClientSocket(httpd_req_t* req) {

  int sock = httpd_req_to_sockfd(req);

  // Disable Nagle's algorithm.
  int enable = 1;

  int result = setsockopt(
    sock,
    IPPROTO_TCP,
    TCP_NODELAY,
    &enable,
    sizeof(enable)
  );

  if (result != 0) {
    Serial.println("[TCP] TCP_NODELAY setting failed.");
  }
}


// Capture handler
static esp_err_t captureHandler(httpd_req_t* req) {
  Serial.println("[Capture] Request received.");

  if (WiFi.status() != WL_CONNECTED || !cameraReady) {
    Serial.println("[Capture] Camera or WiFi unavailable.");
    httpd_resp_set_status(req, "503 Service Unavailable");
    return httpd_resp_send(req, "Camera/WiFi unavailable",
                           HTTPD_RESP_USE_STRLEN);
  }

  optimizeClientSocket(req);

  Serial.println("[Capture] Waiting for camera frame...");

  camera_fb_t* fb = esp_camera_fb_get();

  if (!fb) {
    Serial.println("[Capture] Frame acquisition FAILED.");
    return httpd_resp_send_500(req);
  }

  Serial.printf(
    "[Capture] Frame acquired: %u bytes, %u x %u\n",
    (unsigned int)fb->len,
    fb->width,
    fb->height
  );

  httpd_resp_set_type(req, "image/jpeg");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");

  Serial.println("[Capture] Sending JPEG...");

  esp_err_t result = httpd_resp_send(
    req, (const char*)fb->buf, fb->len
  );

  Serial.printf("[Capture] Send result: %s\n",
                esp_err_to_name(result));

  esp_camera_fb_return(fb);

  Serial.println("[Capture] Frame buffer returned.");

  return result;
}

// ---------------- MJPEG stream endpoint ----------------



static esp_err_t streamHandler(httpd_req_t* req) {

  httpd_resp_set_type(
    req,
    "multipart/x-mixed-replace;boundary=frame"
  );

  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(
    req,
    "Cache-Control",
    "no-store, no-cache, must-revalidate"
  );

  // Restore original TCP socket optimization.
  optimizeClientSocket(req);

  Serial.println("[Stream] Client connected.");

  uint32_t frameCount = 0;
  uint32_t reportStart = millis();
  uint32_t totalCaptureMs = 0;
  uint32_t totalSendMs = 0;

  while (WiFi.status() == WL_CONNECTED) {

    // Measure camera frame acquisition.
    uint32_t captureStart = millis();

    camera_fb_t* fb = esp_camera_fb_get();

    uint32_t captureTime = millis() - captureStart;

    if (fb == NULL) {
      Serial.println("[Stream] Frame acquisition FAILED.");
      vTaskDelay(pdMS_TO_TICKS(50));
      continue;
    }

    // Combine multipart boundary and JPEG header.
    char header[160];

    int headerLength = snprintf(
      header,
      sizeof(header),
      "\r\n--frame\r\n"
      "Content-Type: image/jpeg\r\n"
      "Content-Length: %u\r\n\r\n",
      (unsigned int)fb->len
    );

    esp_err_t result = ESP_OK;

    if (headerLength <= 0 ||
        headerLength >= (int)sizeof(header)) {

      result = ESP_FAIL;

    } else {

      // Send multipart boundary and JPEG header.
      result = httpd_resp_send_chunk(
        req,
        header,
        headerLength
      );
    }

    // Send JPEG image.
    uint32_t sendStart = millis();

    if (result == ESP_OK) {
      result = httpd_resp_send_chunk(
        req,
        (const char*)fb->buf,
        fb->len
      );
    }

    uint32_t sendTime = millis() - sendStart;

    // Record JPEG size.
    size_t jpegSize = fb->len;

    if (result != ESP_OK) {

      Serial.printf(
        "[Stream] Send failed: %s (%d)\n",
        esp_err_to_name(result),
        (int)result
      );

      esp_camera_fb_return(fb);
      break;
    }

    frameCount++;
    totalCaptureMs += captureTime;
    totalSendMs += sendTime;

    // Report performance every 5 seconds.
    if (millis() - reportStart >= 5000UL) {

      float elapsedSeconds =
        (millis() - reportStart) / 1000.0;

      float fps = frameCount / elapsedSeconds;

      float averageCapture =
        (float)totalCaptureMs / frameCount;

      float averageSend =
        (float)totalSendMs / frameCount;

      Serial.printf(
        "[Stream Stats] FPS: %.2f | Avg capture: %.1f ms | "
        "Avg send: %.1f ms | JPEG: %u bytes\n",
        fps,
        averageCapture,
        averageSend,
        (unsigned int)jpegSize
      );

      frameCount = 0;
      totalCaptureMs = 0;
      totalSendMs = 0;
      reportStart = millis();
    }

    // Return camera buffer after sending.
    esp_camera_fb_return(fb);

    // Allow Wi-Fi and other system tasks to run.
    vTaskDelay(pdMS_TO_TICKS(STREAM_FRAME_DELAY_MS));
  }

  Serial.println("[Stream] Client disconnected.");

  return ESP_OK;
}




// ---------------- Start HTTP servers ----------------
void startCameraServers() {
  if (serversStarted || WiFi.status() != WL_CONNECTED || !cameraReady) return;

  httpd_config_t captureConfig = HTTPD_DEFAULT_CONFIG();
  captureConfig.server_port = 80;
  captureConfig.max_open_sockets = 4;
  captureConfig.lru_purge_enable = true;
  captureConfig.send_wait_timeout = 5;
  captureConfig.recv_wait_timeout = 5;

  httpd_uri_t captureURI = {};
  captureURI.uri = "/capture";
  captureURI.method = HTTP_GET;
  captureURI.handler = captureHandler;
  captureURI.user_ctx = NULL;

  if (httpd_start(&captureServer, &captureConfig) == ESP_OK) {
    if (httpd_register_uri_handler(captureServer, &captureURI) == ESP_OK) {
      Serial.println("[HTTP] Snapshot server started on port 80.");
    } else {
      Serial.println("[HTTP] Failed to register capture URI.");
      httpd_stop(captureServer);
      captureServer = NULL;
    }

    if (captureServer != NULL) {
      httpd_uri_t attendanceURI = {};
      attendanceURI.uri = "/attendance";
      attendanceURI.method = HTTP_POST;
      attendanceURI.handler = attendanceHandler;
      attendanceURI.user_ctx = NULL;
      if (httpd_register_uri_handler(captureServer, &attendanceURI) == ESP_OK) {
        Serial.println("[HTTP] Attendance OLED endpoint ready on /attendance.");
      } else {
        Serial.println("[HTTP] Failed to register attendance endpoint.");
      }
    }
  } else {
    captureServer = NULL;
    Serial.println("[HTTP] Snapshot server failed to start.");
  }

  httpd_config_t streamConfig = HTTPD_DEFAULT_CONFIG();
  streamConfig.server_port = 81;
  streamConfig.ctrl_port = 32769;
  streamConfig.max_open_sockets = 2;
  streamConfig.lru_purge_enable = true;
  streamConfig.send_wait_timeout = 10;
  streamConfig.recv_wait_timeout = 5;
  streamConfig.stack_size = 8192;

  httpd_uri_t streamURI = {};
  streamURI.uri = "/stream";
  streamURI.method = HTTP_GET;
  streamURI.handler = streamHandler;
  streamURI.user_ctx = NULL;

  if (httpd_start(&streamServer, &streamConfig) == ESP_OK) {
    if (httpd_register_uri_handler(streamServer, &streamURI) == ESP_OK) {
      Serial.println("[HTTP] Stream server started on port 81.");
    } else {
      Serial.println("[HTTP] Failed to register stream URI.");
      httpd_stop(streamServer);
      streamServer = NULL;
    }
  } else {
    streamServer = NULL;
    Serial.println("[HTTP] Stream server failed to start.");
  }

  serversStarted = (captureServer != NULL && streamServer != NULL);

  if (!serversStarted) {
    Serial.println("[HTTP] One or more servers unavailable.");
  } else {
    Serial.print("[HTTP] Snapshot: http://");
    Serial.print(WiFi.localIP());
    Serial.println("/capture");
    Serial.print("[HTTP] Stream: http://");
    Serial.print(WiFi.localIP());
    Serial.println(":81/stream");
  }
}

// ---------------- Stop HTTP servers ----------------
void stopCameraServers() {
  if (streamServer) {
    httpd_stop(streamServer);
    streamServer = NULL;
    Serial.println("[HTTP] Stream server stopped.");
  }

  if (captureServer) {
    httpd_stop(captureServer);
    captureServer = NULL;
    Serial.println("[HTTP] Snapshot server stopped.");
  }

  serversStarted = false;
}

// ---------------- Wi-Fi connect ----------------
void beginWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  WiFi.persistent(false);

  WiFi.begin(ssid, password);
  WiFi.setTxPower(WIFI_POWER_19_5dBm);

  lastWiFiRetry = millis();
  Serial.printf("[WiFi] Connecting to %s\n", ssid);
}

// ---------------- Wi-Fi maintenance ----------------
void maintainWiFi() {
  if (WiFi.status() == WL_CONNECTED) {
    if (!wasWiFiConnected) {
      wasWiFiConnected = true;
      wifiDisconnectedSince = 0;
      Serial.println("[WiFi] Connection restored.");
      Serial.print("[WiFi] IP: ");
      Serial.println(WiFi.localIP());

      // Start/restart servers after connection is restored.
      startCameraServers();
      oledShow("WiFi connected",
               "IP: " + WiFi.localIP().toString(),
               "Camera servers",
               serversStarted ? "Ready" : "Error");
    }
    wifiDisconnectedSince = 0;
    disconnectedServerStopAt = 0;
    return;
  }

  if (wasWiFiConnected) {
    wasWiFiConnected = false;
    wifiDisconnectedSince = millis();
    disconnectedServerStopAt = millis() + 5000UL;
    Serial.println("[WiFi] Lost connection.");
    oledShow("WiFi disconnected", "Reconnecting...");
  }

  if (wifiDisconnectedSince == 0) {
    wifiDisconnectedSince = millis();
  }

  // Stop HTTP servers a short time after loss, allowing stream clients to exit.
  if (disconnectedServerStopAt != 0 &&
      (long)(millis() - disconnectedServerStopAt) >= 0) {
    stopCameraServers();
    disconnectedServerStopAt = 0;
  }

  // Retry without repeatedly issuing disconnect commands.
  if (millis() - lastWiFiRetry >= WIFI_RETRY_INTERVAL) {
    lastWiFiRetry = millis();
    Serial.println("[WiFi] Retry connection...");
    WiFi.reconnect();
  }

  // Long-term failure recovery: restart only after 3 minutes offline.
  if (millis() - wifiDisconnectedSince >= WIFI_RESTART_TIMEOUT) {
    Serial.println("[WiFi] Offline for 3 minutes. Restarting device.");
    ESP.restart();
  }
}

// ---------------- PIR UDP broadcast ----------------
void sendMotionToBuzzer(int motionState) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[UDP] WiFi offline; motion state not sent.");
    return;
  }

  IPAddress ip = WiFi.localIP();
  IPAddress mask = WiFi.subnetMask();
  IPAddress broadcastIP;

  for (int i = 0; i < 4; i++) {
    broadcastIP[i] = (ip[i] & mask[i]) | (uint8_t)(~mask[i]);
  }

  Serial.printf("[UDP] Sending motion state: %d\n", motionState);
  Serial.print("[UDP] Broadcast address: ");
  Serial.println(broadcastIP);

  udp.beginPacket(broadcastIP, buzzerPort);
  udp.print(motionState == HIGH ? "1" : "0");
  int result = udp.endPacket();

  Serial.println(result == 1 ? "[UDP] Broadcast sent." : "[UDP] Broadcast failed.");
}

// ---------------- Setup ----------------
void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println("\nSMART ATTENDANCE ESP32-CAM");

  pinMode(PIR_PIN, INPUT);
  initializeOLED();
  oledShow("Camera starting...", "Please wait");

  WiFi.onEvent(onWiFiEvent);

  cameraReady = initializeCamera();
  if (!cameraReady) {
    Serial.println("[System] Camera initialization failed.");
    oledShow("Camera ERROR", "Check camera");
    return;
  }

  oledShow("Camera ready", "Connecting WiFi...");
  beginWiFi();

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000UL) {
    delay(250);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    wasWiFiConnected = true;
    wifiDisconnectedSince = 0;
    startCameraServers();
    oledShow("WiFi connected",
             "IP: " + WiFi.localIP().toString(),
             "Camera servers",
             serversStarted ? "Ready" : "Error");
  } else {
    wasWiFiConnected = false;
    wifiDisconnectedSince = millis();
    Serial.println("[WiFi] Initial connection timeout; background retry enabled.");
    oledShow("Camera ready", "WiFi unavailable", "Retrying...");
  }
}

// ---------------- Main loop ----------------
void loop(){
  maintainWiFi();

  static int previousState = -1;
  int state = digitalRead(PIR_PIN);

  if (state != previousState) {
    Serial.println(state == HIGH ? "[PIR] MOTION DETECTED" : "[PIR] No motion");

    // PIR remains independent of the attendance OLED display.
    // Motion status is still sent to the auxiliary ESP32 buzzer over UDP.
    sendMotionToBuzzer(state);
    previousState = state;
  }

  updateAttendanceOLED();
  delay(20); // short loop delay; keep responsiveness
}
