// ============================================================
//  ESP32-C3 A股行情屏 —— 主固件
//  流程: WiFi 连接 → 周期抓取行情（东财/腾讯）→ 渲染 240×320 列表
//  刷新节奏用行情服务器时间戳判断交易时段，无需 NTP/RTC
// ============================================================
#include <Arduino.h>
#include "User_Setup.h"   // 必须先于 TFT_eSPI.h（USER_SETUP_LOADED 模式）
#include <TFT_eSPI.h>
#include <WiFi.h>
#include "config.h"
#include "stocks.h"
#include "ui.h"
#include "battery.h"

static TFT_eSPI tft;
static Quote quotes[WATCHLIST_COUNT];

static bool     haveData   = false;   // 是否已成功拿到过数据
static bool     lastFetchOk= false;
static uint32_t lastTs     = 0;       // 最近一次行情的服务器时间戳
static uint32_t fetchAtMs  = 0;       // 抓取成功时刻（millis），用于推算当前时间
static uint32_t lastFetchMs= 0;
static uint32_t lastClockMs= 0;

static int      gBattSoc   = -1;   // 电量 0..100，-1 = 电量计不在位
static uint32_t lastBattMs = 0;

// 息屏：任意键唤醒，超时自动关背光
static bool     screenOn   = true;
static uint32_t lastActivityMs = 0;
static uint32_t lastBtnMs  = 0;

static bool isKeyPressed() {
  int raw = analogRead(BTN_ADC_PIN);          // 12-bit: 0~4095
  int mv  = (uint32_t)raw * 3300 / 4095;      // → 0~3300mV
  return mv < BTN_PRESS_MV;
}

// 屏幕时钟：服务器时间 + 本地经过时间（秒级足够）
static uint32_t nowEpoch() {
  if (!haveData || !lastTs) return 0;
  return lastTs + (millis() - fetchAtMs) / 1000;
}

static void connectWiFi() {
  log_i("[WiFi] 连接 %s ...", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) {
    delay(200);
    yield();
  }
  log_i("%s", WiFi.status() == WL_CONNECTED ? "[WiFi] 已连接" : "[WiFi] 连接失败，将自动重试");
}

static void doFetch() {
  size_t ok = 0;
  uint32_t serverEpoch = 0;
  bool okF = fetchQuotes(quotes, WATCHLIST_COUNT, &ok, &serverEpoch);
  lastFetchOk = okF;
  if (ok > 0) {
    haveData = true;
    fetchAtMs = millis();
    // 时钟优先用服务器真实时间（HTTP Date 头）：休市时行情时间戳是
    // 昨日的旧值，不能当"现在"用；拿不到 Date 头才退回行情时间戳
    if (serverEpoch) {
      lastTs = serverEpoch;
      log_i("[时钟] 已用服务器时间校准 %lu", (unsigned long)serverEpoch);
    } else {
      uint32_t maxTs = 0;   // 各股时间戳最大值（停牌股时间戳偏旧）
      for (size_t i = 0; i < WATCHLIST_COUNT; i++)
        if (quotes[i].valid && quotes[i].ts > maxTs) maxTs = quotes[i].ts;
      lastTs = maxTs;
    }
  }
  if (screenOn) {
    uiRender(tft, quotes, WATCHLIST_COUNT,
             WiFi.status() == WL_CONNECTED, okF, haveData, lastTs, gBattSoc);
  }
}

void setup() {
  delay(300);
  log_i("=== stockscreen boot ===");
  disableLoopWDT();   // 抓取可能阻塞数秒，避免任务看门狗误杀

  analogReadResolution(12);   // 0~4095

#if TFT_BL_PIN >= 0
  pinMode(TFT_BL_PIN, OUTPUT);
  digitalWrite(TFT_BL_PIN, HIGH);
#endif
  tft.init();
  tft.setRotation(0);       // 画面上下颠倒/镜像时改 1/2/3
  tft.fillScreen(TFT_BLACK);
  uiShowBoot(tft, "A-SHARE TICKER", "ESP32-C3");

  batteryInit();
  connectWiFi();
  lastFetchMs = millis() - REFRESH_TRADING_MS;   // 启动后立刻抓一次
  lastActivityMs = millis();
}

void loop() {
  uint32_t now = millis();
  bool wifiOk = WiFi.status() == WL_CONNECTED;

  // ---- 按键检测（每 100ms 采样一次，去抖）----
  if (now - lastBtnMs >= 100) {
    lastBtnMs = now;
    if (isKeyPressed()) {
      lastActivityMs = now;
      if (!screenOn) {
        digitalWrite(TFT_BL_PIN, HIGH);
        screenOn = true;
        doFetch();   // 唤醒后立即刷新一帧
      }
    }
  }

  // ---- 息屏超时 ----
  if (screenOn && (now - lastActivityMs > SCREEN_TIMEOUT_MS)) {
    digitalWrite(TFT_BL_PIN, LOW);
    screenOn = false;
    log_i("[息屏] %lus 无操作", (unsigned long)SCREEN_TIMEOUT_MS / 1000);
  }

  // ---- WiFi 重连 ----
  if (!wifiOk && now - lastFetchMs > 10000) {
    lastFetchMs = now;
    log_i("[WiFi] 断线，重连...");
    WiFi.disconnect();
    WiFi.reconnect();
  }

  // ---- 行情抓取（息屏时仍保持抓取，唤醒即可见最新数据）----
  if (wifiOk) {
    uint32_t interval = haveData
        ? (isTradingTime(lastTs) ? REFRESH_TRADING_MS : REFRESH_IDLE_MS)
        : 4000;
    if (now - lastFetchMs >= interval) {
      lastFetchMs = now;
      doFetch();
    }
  }

  // 每 5 秒采样电量（I2C 读很快，但没必要每秒读）
  if (now - lastBattMs >= 5000) {
    lastBattMs = now;
    int soc = batterySoc();
    if (soc != gBattSoc) {
      log_i("[电池] SOC %d%%", soc);
      gBattSoc = soc;
    }
  }

  // 每秒局部刷新时钟与状态标签（仅亮屏时渲染）
  if (screenOn && now - lastClockMs >= 1000) {
    lastClockMs = now;
    uiRenderClock(tft, nowEpoch(), gBattSoc);
  }

  delay(20);
}
