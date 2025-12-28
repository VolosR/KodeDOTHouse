#include <lvgl.h>
#include <Arduino.h>
#include "lv_conf.h"
#include "Arduino_GFX_Library.h"
#include "ui.h"
#include <Wire.h>
#include <bb_captouch.h>
#include "esp_timer.h"   // for 1 ms LVGL tick
#include <TCA9555.h>
#include <WiFi.h>
#include <Wire.h>
#include <ESP_I2S.h>
#include <BQ27220.h>
#include <ESP32Time.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <esp_now.h>

esp_now_peer_info_t peerInfo;
uint8_t broadcastAddress[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

typedef struct struct_message {
  int id;
  int value;
} struct_message;

struct_message myData;

// ESP-NOW send callback
void OnDataSent(const wifi_tx_info_t *tx_info, esp_now_send_status_t status) {
  Serial.print("Send status: ");
  Serial.println(status == ESP_NOW_SEND_SUCCESS ? "OK" : "FAIL");

  // If you want destination MAC from tx_info
  if (tx_info) {
    const uint8_t *mac = tx_info->des_addr;   // destination MAC
    Serial.printf("To: %02X:%02X:%02X:%02X:%02X:%02X\n",
                  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  }
}

ESP32Time rtc(0); 
TCA9555 io(0x20);

// time zone and WiFi
int zone = 1;
const char* ntpServer = "pool.ntp.org";          
String ssid = "xxxxxxxxxxxxxxx";
String password = "xxxxxxxxxxxxxxxxxxxx";

#define I2C_SCL_PIN     (47)   /* I2C bus SCL pin */
#define I2C_SDA_PIN     (48)   /* I2C bus SDA pin */
#define I2C_ADDR        (0x20) /* I2C address of the expander */

const int I2S_BCK  = 38;   // Bit clock (SCK)
const int I2S_WS   = 45;   // Word select (LRCLK)
const int I2S_DOUT = 46; 

// -----------------------------------------------------------------------------
// Display configuration
// -----------------------------------------------------------------------------
#define DSP_HOR_RES 410
#define DSP_VER_RES 502
// #define DSP_ROTATION LV_DISPLAY_ROTATION_0  // (not used, rotation via gfx)

// LVGL draw buffer size calculation (LV_COLOR_DEPTH=16 -> 2 bytes per pixel)
//#define DRAW_BUF_SIZE (DSP_HOR_RES * DSP_VER_RES / 10 * (LV_COLOR_DEPTH / 8))

constexpr int LINES = 40;
constexpr size_t BUF_PIXELS = DSP_HOR_RES * LINES;

BQ27220 gauge;

I2SClass i2s;
const int SAMPLE_RATE = 48000;
const int AMPLITUDE   = 500;

// -----------------------------------------------------------------------------
// Global variables / objects
// -----------------------------------------------------------------------------
int bri[6]  = {50, 70, 100, 150, 200, 255}; // UI brightness indicator (not HW)
int bri2[6] = {20, 30, 40, 60, 80, 100};

int b = 1;
int n = 0;
int rssi = 0;

static Arduino_DataBus *gfxBus;
static Arduino_CO5300  *gfx;
static BBCapTouch touch;

static esp_timer_handle_t lvgl_tick_timer = nullptr;  // LVGL 1ms tick

// -----------------------------------------------------------------------------
// Prototypes (LVGL 8 signature)
// -----------------------------------------------------------------------------
void my_disp_flush(lv_disp_drv_t *disp, const lv_area_t *area, lv_color_t *color_p);
void my_touchpad_read(lv_indev_drv_t *indev_drv, lv_indev_data_t *data);

const char* url  = "https://api.thingspeak.com/channels/2995155/fields/1/last.json";
const char* url2 = "https://api.thingspeak.com/channels/2995155/fields/2/last.json";

// Align draw area to even pixels
static void my_rounder_cb(lv_disp_drv_t *disp_drv, lv_area_t *area)
{
  LV_UNUSED(disp_drv);
  area->x1 = (lv_coord_t)(area->x1 & ~1);
  area->y1 = (lv_coord_t)(area->y1 & ~1);
  area->x2 = (lv_coord_t)(area->x2 | 1);
  area->y2 = (lv_coord_t)(area->y2 | 1);
}

// Touch read callback
void my_touchpad_read(lv_indev_drv_t * indev_drv, lv_indev_data_t * data) {
  TOUCHINFO ti;
  if (touch.getSamples(&ti) && ti.count > 0) {
    data->state   = LV_INDEV_STATE_PRESSED;
    data->point.x = ti.x[0];
    data->point.y = ti.y[0];
  } else {
    data->state = LV_INDEV_STATE_RELEASED;
  }
}

// -----------------------------------------------------------------------------
// LVGL 8 — display flush (correct signature + lv_color_t*)
// -----------------------------------------------------------------------------
void my_disp_flush(lv_disp_drv_t * disp, const lv_area_t * area, lv_color_t * color_p) {
  uint32_t w = (uint32_t)lv_area_get_width(area);
  uint32_t h = (uint32_t)lv_area_get_height(area);
  gfx->startWrite();
  gfx->writeAddrWindow(area->x1, area->y1, w, h);
  gfx->writePixels((uint16_t *)color_p, w * h);
  gfx->endWrite();
  lv_disp_flush_ready(disp);  // must signal end of flush
}

// -----------------------------------------------------------------------------
// App variables / logic
// -----------------------------------------------------------------------------
int deb  = 0;
int deb2 = 0;
int deb3 = 0;
int deb4 = 0;

int mode2 = 0;
bool lightSwitch = 0;
bool fanSwitch   = 0;
bool started     = false;
unsigned long timeBuff = 0;

// Connect to WiFi and initialize ESP-NOW
void connectWifi()
{
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, password);

  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.println("Connecting to WiFi...");
  }

  Serial.print("WiFi connected, channel: ");
  Serial.println(WiFi.channel());

  rssi = WiFi.RSSI();

  if (esp_now_init() != ESP_OK) {
    Serial.println("Error initializing ESP-NOW");
    return;
  }

  esp_now_register_send_cb(OnDataSent);

  memset(&peerInfo, 0, sizeof(peerInfo));
  memcpy(peerInfo.peer_addr, broadcastAddress, 6);

  peerInfo.channel = WiFi.channel();   // important
  peerInfo.encrypt = false;

  if (esp_now_add_peer(&peerInfo) != ESP_OK) {
    Serial.println("Failed to add broadcast peer");
    return;
  }

  Serial.println("ESP-NOW broadcast ready");
}

// Set RTC time using NTP
void setTime()
{
  configTime(3600 * zone, 0, ntpServer);
  struct tm timeinfo;
  if (getLocalTime(&timeinfo)){
    rtc.setTimeStruct(timeinfo); 
  }
}

// -----------------------------------------------------------------------------
// SETUP
// -----------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  Serial.println("LVGL with Arduino on Kode Dot");

  connectWifi();
  setTime();

  pinMode(0, INPUT_PULLUP);  // digitalRead(0) used in loop

  /* ─── Display configuration ─── */
  gfxBus = new Arduino_ESP32QSPI(9, 17, 15, 14, 16, 10);
  gfx = new Arduino_CO5300(gfxBus, 8, 0, 0, DSP_HOR_RES, DSP_VER_RES, 22, 0, 0, 0);

  if (!gfx->begin()) {
    Serial.println("Display initialization failed");
    while (true) delay(1000);
  }

  gfx->setRotation(0);           
  gfx->setBrightness(bri[b]);   
  gfx->fillScreen(BLACK);
  Serial.println("Display initialized");

  /* ─── Touch panel configuration ─── */
  if (touch.init(48, 47, -1, -1, 400000) == CT_SUCCESS) {
    touch.setOrientation(0, DSP_HOR_RES, DSP_VER_RES);
    Serial.printf("Touch OK. Type=%d\n", touch.sensorType());
  } else {
    Serial.println("Touch initialization failed");
  }

  /* ─── Initialize LVGL ─── */
  lv_init();

  lv_color_t *lv_buf1 = (lv_color_t*) heap_caps_malloc(
    BUF_PIXELS * sizeof(lv_color_t),
    MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);

  lv_color_t *lv_buf2 = (lv_color_t*) heap_caps_malloc(
    BUF_PIXELS * sizeof(lv_color_t),
    MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);

  static lv_disp_draw_buf_t draw_buf;
  lv_disp_draw_buf_init(&draw_buf, lv_buf1, lv_buf2, BUF_PIXELS);

  static lv_disp_drv_t disp_drv;
  lv_disp_drv_init(&disp_drv);
  disp_drv.hor_res  = DSP_HOR_RES;
  disp_drv.ver_res  = DSP_VER_RES;
  disp_drv.flush_cb = my_disp_flush;
  disp_drv.rounder_cb = my_rounder_cb;
  disp_drv.draw_buf = &draw_buf;
  lv_disp_drv_register(&disp_drv);

  static lv_indev_drv_t indev_drv;
  lv_indev_drv_init(&indev_drv);
  indev_drv.type    = LV_INDEV_TYPE_POINTER;
  indev_drv.read_cb = my_touchpad_read;
  lv_indev_drv_register(&indev_drv);

  // LVGL tick every 1 ms using ESP timer
  const esp_timer_create_args_t periodic_timer_args = {
    .callback = [](void*) { lv_tick_inc(1); },
    .arg = nullptr,
    .dispatch_method = ESP_TIMER_TASK,
    .name = "lvgl_tick"
  };
  esp_timer_create(&periodic_timer_args, &lvgl_tick_timer);
  esp_timer_start_periodic(lvgl_tick_timer, 1000); // 1000 us = 1 ms

  Wire.begin(48, 47);   
  Wire.setClock(400000);
  io.begin();            // initialize IO expander
  
  io.pinMode1(6, INPUT);   // buttons
  io.pinMode1(7, INPUT);
  io.pinMode1(8, INPUT);
  io.pinMode1(9, INPUT);
  io.pinMode1(11, INPUT);

  io.pinMode1(3, OUTPUT);
  io.write1(3, 1); 

  i2s.setPins(I2S_BCK, I2S_WS, I2S_DOUT, -1);
  if (!i2s.begin(I2S_MODE_STD, SAMPLE_RATE, I2S_DATA_BIT_WIDTH_32BIT,
                 I2S_SLOT_MODE_MONO, I2S_STD_SLOT_LEFT)) {
    Serial.println("I2S init failed!");
    while (1);
  }

  if (!gauge.begin()) {
    Serial.println("BQ27220 not found!");
    while (1) delay(1000);
  }

  ui_init();
}

// Simple beep using I2S
void beep(int freq, int duration_ms) {
  int32_t sample = AMPLITUDE;
  int halfPeriodSamples = SAMPLE_RATE / (2 * freq);
  int totalSamples = (SAMPLE_RATE * duration_ms) / 1000;

  for (int i = 0; i < totalSamples; i++) {
    if (i % halfPeriodSamples == 0) sample = -sample;
    i2s.write(sample);
  }
}

// Fetch data from ThingSpeak (field 1)
void getData()
{
  HTTPClient http;
  http.begin(url);

  int code = http.GET();
  if (code == 200) {
    String payload = http.getString();
    Serial.println(payload);

    StaticJsonDocument<256> doc;
    DeserializationError err = deserializeJson(doc, payload);

    if (!err) {
      const char* created = doc["created_at"];
      float temperature = doc["field1"];

      Serial.print("Time: ");
      Serial.println(created);

      Serial.print("Temperature: ");
      Serial.print(temperature);
      Serial.println(" C");

      lv_label_set_text(ui_houseTempLBL, String(temperature,1).c_str());
      lv_label_set_text(ui_updatedLBL, created);

    } else {
      Serial.println("JSON parse error");
    }
  } else {
    Serial.print("HTTP error: ");
    Serial.println(code);
  }

  http.end();
}

// Fetch data from ThingSpeak (field 2)
void getData2()
{
  HTTPClient http;
  http.begin(url2);

  int code = http.GET();
  if (code == 200) {
    String payload = http.getString();
    Serial.println(payload);

    StaticJsonDocument<256> doc;
    DeserializationError err = deserializeJson(doc, payload);

    if (!err) {
      const char* created = doc["created_at"];
      float temperature = doc["field2"];

      Serial.print("Time: ");
      Serial.println(created);

      Serial.print("Temperature: ");
      Serial.print(temperature);
      Serial.println(" C");

      lv_label_set_text(ui_houseTempLBL1, String(temperature,1).c_str());
      lv_label_set_text(ui_updatedLBL1, created);

    } else {
      Serial.println("JSON parse error");
    }
  } else {
    Serial.print("HTTP error: ");
    Serial.println(code);
  }

  http.end();
}

void loop() {
  ...
}
