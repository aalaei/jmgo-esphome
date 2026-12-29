#pragma once
// JMGO projector LAN + BLE wake helpers for ESPHome.
// Framework: ESP-IDF (NimBLE via IDF native stack).
// BLE is initialized by the monitor task once the network is connected -
// avoids RF coexistence init ordering issues on ESP32-C3.
// TCP uses POSIX sockets via lwIP (no WiFi.h needed).
//
// Key IDs and macros live in the YAML (substitutions + scripts).
// This file provides LAN keys, the status monitor and BLE wake;
// jmgo_power.h builds the On/Asleep/Off control on top.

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
#include <string>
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

// The projector's remote service silently drops some ordinary key messages, for
// example Pause (127) and Play/Pause (85). Its game controller message is not
// filtered: it injects any Android key code, pressing and releasing it in one go.
static std::string jmgo_direct_key_packet(uint16_t key_id) {
  auto varint = [](size_t n) {
    std::string out;
    for (; n > 127; n >>= 7) out += (char) ((n & 0x7f) | 0x80);
    return out + (char) n;
  };
  auto field = [&varint](uint8_t number, const std::string& value) {
    return std::string(1, (char) (number << 3 | 2)) + varint(value.size()) + value;
  };
  // source 257 = keyboard, deviceId -1 = virtual, inputType 0 = key press
  const std::string text = "JMGO_CONTROLLER_JOYSTICK:{\"source\":257,\"deviceId\":-1,\"inputType\":0,"
                           "\"keys\":[{\"code\":" + std::to_string(key_id) + ",\"value\":1}]}";
  const std::string msg = field(2, field(4, field(1, "com.google.tv.string") + field(2, text)));
  return varint(msg.size()) + msg;
}

static void jmgo_key_direct(uint16_t key_id) {
  const std::string pkt = jmgo_direct_key_packet(key_id);
  if (!jmgo_lan_send((const uint8_t*) pkt.data(), pkt.size())) ESP_LOGW("jmgo", "Sending key %u failed", key_id);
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

// Powers on a projector that is off. Blocks ~4 s; runs in the power task.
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

#include "jmgo_power.h"

static void jmgo_power_task(void*) {
  for (;;) {
    jmgo_power_step();
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

// Start the background tasks. Call repeatedly once the network is up; starts only once.
static void jmgo_start(uint16_t sleep_key_id) {
  static bool started = false;
  if (started || jmgo_projector_ip_u32 == 0) return;
  started = true;
  jmgo_sleep_key_id = sleep_key_id;
  if (xTaskCreate(jmgo_monitor_task, "jmgo_mon", 5120, nullptr, 1, nullptr) != pdPASS ||
      xTaskCreate(jmgo_power_task, "jmgo_pwr", 4096, nullptr, 1, nullptr) != pdPASS)
    ESP_LOGE("jmgo", "Not enough memory to start the background tasks");
}
