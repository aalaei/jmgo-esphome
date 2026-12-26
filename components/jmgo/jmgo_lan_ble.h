#pragma once
// JMGO projector LAN + BLE wake helpers for ESPHome.
// Framework: ESP-IDF (NimBLE via IDF native stack).
// BLE is initialized by the monitor task once the network is connected -
// avoids RF coexistence init ordering issues on ESP32-C3.
// TCP uses POSIX sockets via lwIP (no WiFi.h needed).
//
// Key IDs and macros live in the YAML (substitutions + scripts).
// This file provides LAN keys, the status monitor, BLE wake and jmgo_press().

#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_gap.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include <fcntl.h>
#include <errno.h>
#include <string.h>
#include <atomic>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "jmgo_ble_hid.h"

// BLE wake advertising payloads.
// Bytes 3-8 are the projector BLE MAC in reverse byte order.
// If your projector does not wake up, sniff its BLE MAC with nRF Connect,
// reverse the bytes, and replace all 6 bytes in every row.
static const uint8_t JMGO_WAKE_PAYLOADS[][14] = {
  {0x46,0x00,0x01,0x0D,0x14,0x3D,0x51,0xED,0xF0,0xff,0xff,0xff,0xff,0xff},
  {0x46,0x00,0x02,0x0D,0x14,0x3D,0x51,0xED,0xF0,0xff,0xff,0xff,0xff,0xff},
  {0x46,0x00,0x03,0x0D,0x14,0x3D,0x51,0xED,0xF0,0xff,0xff,0xff,0xff,0xff},
  {0x46,0x00,0x04,0x0D,0x14,0x3D,0x51,0xED,0xF0,0xff,0xff,0xff,0xff,0xff},
  {0x46,0x00,0x05,0x0D,0x14,0x3D,0x51,0xED,0xF0,0xff,0xff,0xff,0xff,0xff},
};

// TCP/LAN via POSIX sockets (lwIP).

static uint32_t jmgo_projector_ip_u32 = 0;
static const uint16_t JMGO_LAN_PORT = 9005;

static void jmgo_set_projector_ip(const char* ip_str) {
  jmgo_projector_ip_u32 = inet_addr(ip_str);
}

static bool jmgo_lan_send(const uint8_t* data, size_t len) {
  if (jmgo_projector_ip_u32 == 0) return false;
  // :: prefix avoids collision with esphome::socket namespace
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return false;

  int flags = ::fcntl(fd, F_GETFL, 0);
  ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(JMGO_LAN_PORT);
  addr.sin_addr.s_addr = jmgo_projector_ip_u32;

  int r = ::connect(fd, (struct sockaddr*)&addr, sizeof(addr));
  if (r < 0 && errno != EINPROGRESS) { ::close(fd); return false; }

  fd_set wfds;
  FD_ZERO(&wfds);
  FD_SET(fd, &wfds);
  struct timeval tv = {3, 0};
  r = ::select(fd + 1, NULL, &wfds, NULL, &tv);
  if (r <= 0) { ::close(fd); return false; }

  int err = 0;
  socklen_t errlen = sizeof(err);
  ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &errlen);
  if (err != 0) { ::close(fd); return false; }

  ::fcntl(fd, F_SETFL, flags);
  struct timeval stv = {3, 0};
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));

  int n = ::send(fd, data, len, 0);
  ::close(fd);
  return n == (int)len;
}

// Generic key press+release. Builds protobuf packet from key_id.
// Packet layout (key_id < 128, 9 bytes):
//   [total_len, 0x12, inner_len, 0x0a, iii_len, 0x08, key_id, 0x10, press]
// For key_id >= 128 a 2-byte varint is used (10 bytes total).
static void jmgo_key(uint16_t key_id, uint32_t hold_ms = 120, uint32_t after_ms = 120) {
  if (key_id < 128) {
    uint8_t pkt[] = {0x08, 0x12, 0x06, 0x0a, 0x04, 0x08, (uint8_t)key_id, 0x10, 0x01};
    jmgo_lan_send(pkt, sizeof(pkt));
    esphome::delay(hold_ms);
    pkt[8] = 0x00;
    jmgo_lan_send(pkt, sizeof(pkt));
  } else {
    uint8_t pkt[] = {0x09, 0x12, 0x07, 0x0a, 0x05, 0x08,
                     (uint8_t)((key_id & 0x7f) | 0x80),
                     (uint8_t)(key_id >> 7),
                     0x10, 0x01};
    jmgo_lan_send(pkt, sizeof(pkt));
    esphome::delay(hold_ms);
    pkt[9] = 0x00;
    jmgo_lan_send(pkt, sizeof(pkt));
  }
  esphome::delay(after_ms);
}

// BLE (IDF native NimBLE), started by the monitor task so it never runs
// during ESPHome setup(), avoiding RF coexistence init issues.

static volatile bool jmgo_nimble_synced = false;
static bool jmgo_ble_started = false;

static void jmgo_ble_on_sync(void) { jmgo_nimble_synced = true; }

static void jmgo_ble_host_task(void* param) {
  nimble_port_run();
  nimble_port_freertos_deinit();
}

static void jmgo_ble_init() {
  if (jmgo_ble_started) return;
  jmgo_ble_started = true;

  esp_err_t ret = nimble_port_init();
  if (ret != ESP_OK) {
    ESP_LOGE("jmgo", "nimble_port_init failed: %d", ret);
    return;
  }
  ble_hs_cfg.sync_cb = jmgo_ble_on_sync;
  if (!jmgo_hid_setup()) return;
  nimble_port_freertos_init(jmgo_ble_host_task);

  uint32_t t0 = esphome::millis();
  while (!jmgo_nimble_synced && esphome::millis() - t0 < 5000) esphome::delay(10);
  if (!jmgo_nimble_synced)
    ESP_LOGE("jmgo", "NimBLE host did not sync within 5 s");
}

static void jmgo_ble_advertise_one(const uint8_t* mfr, size_t mfr_len) {
  uint8_t adv_raw[31];
  adv_raw[0] = (uint8_t)(1 + mfr_len);
  adv_raw[1] = 0xFF;
  memcpy(&adv_raw[2], mfr, mfr_len);
  ble_gap_adv_set_data(adv_raw, (int)(2 + mfr_len));
  struct ble_gap_adv_params params;
  memset(&params, 0, sizeof(params));
  params.conn_mode = BLE_GAP_CONN_MODE_NON;
  params.disc_mode = BLE_GAP_DISC_MODE_NON;
  params.itvl_min = 0x20;
  params.itvl_max = 0x40;
  ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, NULL, BLE_HS_FOREVER, &params, NULL, NULL);
  esphome::delay(250);
  ble_gap_adv_stop();
  esphome::delay(30);
}

// Powers on a projector that is off. Blocks ~4 s; runs in the wake task.
static void jmgo_ble_wake_burst() {
  if (!jmgo_nimble_synced) {
    ESP_LOGE("jmgo", "BLE not ready, skipping wake burst");
    return;
  }
  jmgo_hid_adv_paused = true;  // only one advertisement can run at a time
  ble_gap_adv_stop();
  uint32_t start = esphome::millis();
  while (esphome::millis() - start < 4000) {
    for (int i = 0; i < 5; i++) {
      jmgo_ble_advertise_one(JMGO_WAKE_PAYLOADS[i], sizeof(JMGO_WAKE_PAYLOADS[i]));
      if (esphome::millis() - start >= 4000) break;
    }
  }
  ble_gap_adv_stop();
  jmgo_hid_adv_paused = false;
  jmgo_hid_advertise();
}

// Projector status, from which TCP ports accept a connection.
//   9005 (JMGO remote) open  -> on
//   only 8009 (Cast) open    -> asleep: Android TV's standby firewall blocks
//                               9005 but exempts Cast
//   neither                  -> off (or not on the network)

enum class JmgoState : uint8_t { UNKNOWN, ON, ASLEEP, OFF };
static std::atomic<JmgoState> jmgo_state{JmgoState::UNKNOWN};
static const uint16_t JMGO_CAST_PORT = 8009;

static const char* jmgo_state_text(JmgoState state) {
  switch (state) {
    case JmgoState::ON: return "On";
    case JmgoState::ASLEEP: return "Asleep";
    case JmgoState::OFF: return "Off";
    default: return "Unknown";
  }
}

static bool jmgo_port_open(uint16_t port) {
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return false;
  ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = jmgo_projector_ip_u32;
  bool open = false;
  if (::connect(fd, (struct sockaddr*) &addr, sizeof(addr)) == 0 || errno == EINPROGRESS) {
    fd_set wfds;
    FD_ZERO(&wfds);
    FD_SET(fd, &wfds);
    struct timeval tv = {0, 700000};
    if (::select(fd + 1, NULL, &wfds, NULL, &tv) > 0) {
      int err = 0;
      socklen_t len = sizeof(err);
      open = ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0;
    }
  }
  ::close(fd);
  return open;
}

static JmgoState jmgo_probe() {
  if (jmgo_port_open(JMGO_LAN_PORT)) return JmgoState::ON;
  return jmgo_port_open(JMGO_CAST_PORT) ? JmgoState::ASLEEP : JmgoState::OFF;
}

static void jmgo_monitor_task(void*) {
  jmgo_ble_init();
  JmgoState last = JmgoState::UNKNOWN;
  int same = 0;
  for (;;) {
    JmgoState now = jmgo_probe();
    same = now == last ? same + 1 : 1;
    last = now;
    // An open port is proof; a closed one could be a lost packet, so leaving
    // "on" takes three matching probes.
    if (now == JmgoState::ON || same >= 3) jmgo_state = now;
    jmgo_hid_tick();
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

// Start the monitor. Call repeatedly once the network is up; starts only once.
static void jmgo_start() {
  static bool started = false;
  if (started || jmgo_projector_ip_u32 == 0) return;
  started = xTaskCreate(jmgo_monitor_task, "jmgo_mon", 5120, nullptr, 1, nullptr) == pdPASS;
  if (!started) ESP_LOGE("jmgo", "Not enough memory to start the monitor task");
}

// Wake / power on, in a background task so the main loop is never blocked.
// Requests made while one is running are ignored.

static std::atomic<bool> jmgo_wake_busy{false};

static void jmgo_wake_from_sleep() {
  // Left Shift wakes the projector like any other key, but cannot click
  // anything if it turns out to be awake already.
  for (int attempt = 0; attempt < 2; attempt++) {
    // After an ESP32 reboot the projector may need a moment to reconnect.
    for (int i = 0; i < 50 && !jmgo_hid_ready; i++) esphome::delay(100);
    if (!jmgo_hid_press(0x02, 0)) continue;
    for (int i = 0; i < 50; i++) {
      if (jmgo_state == JmgoState::ON) {
        ESP_LOGI("jmgo", "Projector woken by Bluetooth key press");
        return;
      }
      esphome::delay(100);
    }
  }
  if (jmgo_hid_ready)
    ESP_LOGW("jmgo", "Projector did not wake up after a Bluetooth key press");
  else
    ESP_LOGW("jmgo", "Cannot wake: Bluetooth keyboard not connected. Pair it once with \"Pair Bluetooth Remote\"");
}

static void jmgo_wake_task(void* param) {
  const bool burst_only = param != nullptr;
  const JmgoState state = jmgo_state;
  if (burst_only || state == JmgoState::OFF || state == JmgoState::UNKNOWN)
    jmgo_ble_wake_burst();
  else if (state == JmgoState::ASLEEP)
    jmgo_wake_from_sleep();
  jmgo_wake_busy = false;
  vTaskDelete(nullptr);
}

static void jmgo_wake_async(bool burst_only = false) {
  if (jmgo_wake_busy.exchange(true)) return;
  if (xTaskCreate(jmgo_wake_task, "jmgo_wake", 4096, burst_only ? (void*) 1 : nullptr, 1, nullptr) != pdPASS) {
    ESP_LOGE("jmgo", "Not enough memory to start the wake task");
    jmgo_wake_busy = false;
  }
}

// Remote button: like on the real remote, any key wakes a sleeping projector
// (and does nothing else); otherwise the key is sent over the LAN.
static void jmgo_press(uint16_t key_id) {
  if (jmgo_state == JmgoState::ASLEEP)
    jmgo_wake_async();
  else
    jmgo_key(key_id);
}
