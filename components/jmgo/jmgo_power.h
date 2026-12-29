#pragma once
// One settable power state: On / Asleep / Off.
//
// jmgo_set_power() records the wanted state; a background task gets the
// projector there by whichever route works from its current state:
//
//   from \ to   On                  Asleep         Off
//   On          -                   Sleep key      hold Sleep key 3 s
//   Asleep      Bluetooth key       -              wake, then hold Sleep key
//   Off         BLE wake burst      not possible   -
//
// Included at the end of jmgo_lan_ble.h, which provides everything used here.

static uint16_t jmgo_sleep_key_id = 2011;
// Wanted state while a change is in progress, UNKNOWN when idle.
static std::atomic<JmgoState> jmgo_target{JmgoState::UNKNOWN};
static std::atomic<bool> jmgo_burst_requested{false};

// What to show on controls: the wanted state during a change, else the real
// one. If a change fails, this falls back to the real state by itself.
static JmgoState jmgo_shown_state() {
  JmgoState target = jmgo_target;
  return target != JmgoState::UNKNOWN ? target : jmgo_state.load();
}

static void jmgo_set_power(JmgoState target) { jmgo_target = target; }

static bool jmgo_wait_state(JmgoState wanted, uint32_t timeout_ms) {
  for (uint32_t t = 0; t < timeout_ms; t += 100) {
    if (jmgo_state == wanted) return true;
    esphome::delay(100);
  }
  return jmgo_state == wanted;
}

static bool jmgo_wake_from_sleep() {
  // Left Shift wakes the projector like any other key, but cannot click
  // anything if it turns out to be awake already.
  for (int attempt = 0; attempt < 2; attempt++) {
    // After an ESP32 reboot the projector may need a moment to reconnect.
    for (int i = 0; i < 50 && !jmgo_hid_ready; i++) esphome::delay(100);
    if (jmgo_hid_press(0x02, 0) && jmgo_wait_state(JmgoState::ON, 5000)) return true;
  }
  if (!jmgo_hid_ready)
    ESP_LOGW("jmgo", "Bluetooth keyboard not connected. Pair it once with \"Pair Bluetooth Remote\"");
  return false;
}

static bool jmgo_go_on() {
  if (jmgo_state == JmgoState::ON) {
    // The status lags ~10 s behind a sleep started elsewhere, so nudge it anyway.
    jmgo_hid_press(0x02, 0);
    return true;
  }
  for (int attempt = 0; attempt < 2 && jmgo_state != JmgoState::ASLEEP; attempt++) {
    jmgo_ble_wake_burst();
    // Booting takes a while; it can look asleep before the remote port opens.
    if (jmgo_wait_state(JmgoState::ON, 60000)) return true;
  }
  return jmgo_state == JmgoState::ASLEEP && jmgo_wake_from_sleep();
}

static bool jmgo_go_asleep() {
  if (jmgo_state == JmgoState::ASLEEP) return true;
  if (jmgo_state != JmgoState::ON) {
    ESP_LOGW("jmgo", "Projector is off; it can only be put to sleep while on");
    return false;
  }
  jmgo_key(jmgo_sleep_key_id);
  return jmgo_wait_state(JmgoState::ASLEEP, 30000);
}

static bool jmgo_go_off() {
  if (jmgo_state == JmgoState::ASLEEP) {
    if (!jmgo_wake_from_sleep()) return false;
    esphome::delay(3000);  // let the UI settle before holding a key
  }
  if (jmgo_state == JmgoState::ON) {
    // Holding Sleep opens the power menu, which powers off after a countdown.
    jmgo_key(jmgo_sleep_key_id, 3000, 0);
  }
  return jmgo_wait_state(JmgoState::OFF, 60000);
}

static void jmgo_power_step() {
  if (jmgo_burst_requested.exchange(false)) jmgo_ble_wake_burst();
  JmgoState target = jmgo_target;
  if (target == JmgoState::UNKNOWN) return;
  bool ok = target == JmgoState::ON ? jmgo_go_on() : target == JmgoState::ASLEEP ? jmgo_go_asleep() : jmgo_go_off();
  if (ok)
    ESP_LOGI("jmgo", "Projector is now: %s", jmgo_state_text(target));
  else
    ESP_LOGW("jmgo", "Could not switch projector to %s; it is %s", jmgo_state_text(target),
             jmgo_state_text(jmgo_state));
  // Keep a different request that arrived meanwhile; it runs next.
  jmgo_target.compare_exchange_strong(target, JmgoState::UNKNOWN);
}

// Remote button. On: send the key over Wi-Fi. Asleep: only wake the projector,
// like the real remote. Changing state or off: ignored.
// direct: use jmgo_key_direct(), for keys the normal key message does not pass.
static void jmgo_press(uint16_t key_id, bool direct = false) {
  JmgoState shown = jmgo_shown_state();
  if (shown == JmgoState::ASLEEP)
    jmgo_set_power(JmgoState::ON);
  else if (shown == JmgoState::ON && jmgo_state == JmgoState::ON)
    direct ? jmgo_key_direct(key_id) : jmgo_key(key_id);
  else
    ESP_LOGD("jmgo", "Key %u ignored: projector is not on", key_id);
}
