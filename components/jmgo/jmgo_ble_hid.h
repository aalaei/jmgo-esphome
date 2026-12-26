#pragma once
// Bluetooth LE keyboard (HID over GATT, NimBLE peripheral).
//
// In standby the projector ignores the BLE wake advert and firewalls its LAN
// remote port, but a key press from a bonded Bluetooth keyboard wakes it, which
// is exactly how the JMGO remote does it. Pair once from the projector's
// Bluetooth settings; the bond is kept in NVS and the projector reconnects.

#include "host/ble_hs.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_store.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include <atomic>
#include <string.h>

extern "C" void ble_store_config_init(void);

static const char* const JMGO_HID_NAME = "ESPHome Remote";
static const uint16_t JMGO_HID_APPEARANCE = 0x03C1;  // keyboard
static const uint32_t JMGO_PAIRING_MS = 120000;

static const uint8_t JMGO_HID_REPORT_MAP[] = {
  0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x01,              // keyboard, report ID 1
  0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01,  // 8 modifier bits
  0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
  0x95, 0x01, 0x75, 0x08, 0x81, 0x01,                          // reserved byte
  0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0x65,              // 6 key slots
  0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00, 0xC0,
};
static const uint8_t JMGO_HID_INFO[] = {0x11, 0x01, 0x00, 0x03};  // HID 1.11, remote wake
static const uint8_t JMGO_HID_REPORT_REF[] = {0x01, 0x01};        // report ID 1, input
static const uint8_t JMGO_HID_PNP_ID[] = {0x02, 0x3A, 0x30, 0x01, 0x40, 0x00, 0x01};
static const uint8_t JMGO_HID_BATTERY[] = {100};
static const uint8_t JMGO_HID_PROTOCOL[] = {0x01};  // report protocol
static const uint8_t JMGO_HID_EMPTY_REPORT[8] = {};

struct JmgoHidValue { const uint8_t* data; uint16_t len; };
static const JmgoHidValue JMGO_VAL_MAP{JMGO_HID_REPORT_MAP, sizeof(JMGO_HID_REPORT_MAP)};
static const JmgoHidValue JMGO_VAL_INFO{JMGO_HID_INFO, sizeof(JMGO_HID_INFO)};
static const JmgoHidValue JMGO_VAL_REF{JMGO_HID_REPORT_REF, sizeof(JMGO_HID_REPORT_REF)};
static const JmgoHidValue JMGO_VAL_PNP{JMGO_HID_PNP_ID, sizeof(JMGO_HID_PNP_ID)};
static const JmgoHidValue JMGO_VAL_BATT{JMGO_HID_BATTERY, sizeof(JMGO_HID_BATTERY)};
static const JmgoHidValue JMGO_VAL_PROTO{JMGO_HID_PROTOCOL, sizeof(JMGO_HID_PROTOCOL)};
static const JmgoHidValue JMGO_VAL_REPORT{JMGO_HID_EMPTY_REPORT, sizeof(JMGO_HID_EMPTY_REPORT)};

static uint16_t jmgo_hid_report_handle = 0;
static uint16_t jmgo_hid_battery_handle = 0;
static std::atomic<uint16_t> jmgo_hid_conn{BLE_HS_CONN_HANDLE_NONE};
static std::atomic<bool> jmgo_hid_ready{false};       // bonded, encrypted and subscribed
static std::atomic<bool> jmgo_hid_pairing{false};
static std::atomic<bool> jmgo_hid_adv_paused{false};  // the wake burst owns the advertiser
static std::atomic<uint32_t> jmgo_hid_pairing_start{0};
// Bonds that existed when the current peer connected, to reject strangers.
static ble_addr_t jmgo_hid_known[8];
static int jmgo_hid_known_count = 0;

static int jmgo_hid_access(uint16_t, uint16_t, struct ble_gatt_access_ctxt* ctxt, void* arg) {
  if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) return 0;  // control point / protocol mode: ignored
  auto* value = static_cast<const JmgoHidValue*>(arg);
  return os_mbuf_append(ctxt->om, value->data, value->len) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int jmgo_hid_register() {
  static const ble_uuid16_t SVC_HID = BLE_UUID16_INIT(0x1812), SVC_BATT = BLE_UUID16_INIT(0x180F),
                            SVC_INFO = BLE_UUID16_INIT(0x180A), CHR_INFO = BLE_UUID16_INIT(0x2A4A),
                            CHR_MAP = BLE_UUID16_INIT(0x2A4B), CHR_CTRL = BLE_UUID16_INIT(0x2A4C),
                            CHR_REPORT = BLE_UUID16_INIT(0x2A4D), CHR_PROTO = BLE_UUID16_INIT(0x2A4E),
                            CHR_BATT = BLE_UUID16_INIT(0x2A19), CHR_PNP = BLE_UUID16_INIT(0x2A50),
                            DSC_REF = BLE_UUID16_INIT(0x2908);
  static struct ble_gatt_dsc_def report_dsc[2] = {};
  static struct ble_gatt_chr_def hid[6] = {}, batt[2] = {}, info[2] = {};
  static struct ble_gatt_svc_def services[4] = {};

  auto chr = [](struct ble_gatt_chr_def& c, const ble_uuid16_t& uuid, const JmgoHidValue& value, uint32_t flags) {
    c.uuid = &uuid.u;
    c.access_cb = jmgo_hid_access;
    c.arg = const_cast<JmgoHidValue*>(&value);
    c.flags = flags;
  };
  const uint32_t read_enc = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC;
  chr(hid[0], CHR_INFO, JMGO_VAL_INFO, read_enc);
  chr(hid[1], CHR_MAP, JMGO_VAL_MAP, read_enc);
  chr(hid[2], CHR_CTRL, JMGO_VAL_PROTO, BLE_GATT_CHR_F_WRITE_NO_RSP);
  chr(hid[3], CHR_PROTO, JMGO_VAL_PROTO, read_enc | BLE_GATT_CHR_F_WRITE_NO_RSP);
  chr(hid[4], CHR_REPORT, JMGO_VAL_REPORT, read_enc | BLE_GATT_CHR_F_NOTIFY);
  hid[4].val_handle = &jmgo_hid_report_handle;
  hid[4].descriptors = report_dsc;
  report_dsc[0].uuid = &DSC_REF.u;
  report_dsc[0].att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC;
  report_dsc[0].access_cb = jmgo_hid_access;
  report_dsc[0].arg = const_cast<JmgoHidValue*>(&JMGO_VAL_REF);
  chr(batt[0], CHR_BATT, JMGO_VAL_BATT, BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY);
  batt[0].val_handle = &jmgo_hid_battery_handle;
  chr(info[0], CHR_PNP, JMGO_VAL_PNP, BLE_GATT_CHR_F_READ);

  const ble_uuid16_t* uuids[] = {&SVC_HID, &SVC_BATT, &SVC_INFO};
  const struct ble_gatt_chr_def* chrs[] = {hid, batt, info};
  for (int i = 0; i < 3; i++) {
    services[i].type = BLE_GATT_SVC_TYPE_PRIMARY;
    services[i].uuid = &uuids[i]->u;
    services[i].characteristics = chrs[i];
  }
  int rc = ble_gatts_count_cfg(services);
  return rc != 0 ? rc : ble_gatts_add_svcs(services);
}

static void jmgo_hid_load_known() {
  if (ble_store_util_bonded_peers(jmgo_hid_known, &jmgo_hid_known_count, 8) != 0) jmgo_hid_known_count = 0;
}

static int jmgo_hid_gap_event(struct ble_gap_event* event, void*);

// Advertise as a connectable keyboard: while pairing, or so that an already
// bonded projector can reconnect. Does nothing when connected or paused.
static void jmgo_hid_advertise() {
  if (jmgo_hid_adv_paused || jmgo_hid_conn != BLE_HS_CONN_HANDLE_NONE || ble_gap_adv_active()) return;
  const bool pairing = jmgo_hid_pairing;
  if (!pairing) {
    jmgo_hid_load_known();
    if (jmgo_hid_known_count == 0) return;
  }
  static const ble_uuid16_t HID_UUID = BLE_UUID16_INIT(0x1812);
  struct ble_hs_adv_fields fields;
  memset(&fields, 0, sizeof(fields));
  fields.flags = BLE_HS_ADV_F_BREDR_UNSUP | (pairing ? BLE_HS_ADV_F_DISC_GEN : 0);
  fields.appearance = JMGO_HID_APPEARANCE;
  fields.appearance_is_present = 1;
  fields.uuids16 = &HID_UUID;
  fields.num_uuids16 = 1;
  fields.uuids16_is_complete = 1;
  fields.name = (const uint8_t*) JMGO_HID_NAME;
  fields.name_len = strlen(JMGO_HID_NAME);
  fields.name_is_complete = 1;
  int rc = ble_gap_adv_set_fields(&fields);
  if (rc == 0) {
    struct ble_gap_adv_params params;
    memset(&params, 0, sizeof(params));
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = pairing ? BLE_GAP_DISC_MODE_GEN : BLE_GAP_DISC_MODE_NON;
    params.itvl_min = BLE_GAP_ADV_ITVL_MS(60);
    params.itvl_max = BLE_GAP_ADV_ITVL_MS(100);
    rc = ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, NULL, BLE_HS_FOREVER, &params, jmgo_hid_gap_event, NULL);
  }
  if (rc != 0 && rc != BLE_HS_EALREADY) ESP_LOGW("jmgo", "Keyboard advertising failed: %d", rc);
}

static int jmgo_hid_gap_event(struct ble_gap_event* event, void*) {
  struct ble_gap_conn_desc desc;
  switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
      if (event->connect.status != 0) {
        jmgo_hid_advertise();
        break;
      }
      jmgo_hid_load_known();
      jmgo_hid_conn = event->connect.conn_handle;
      ble_gap_security_initiate(event->connect.conn_handle);
      break;

    case BLE_GAP_EVENT_ENC_CHANGE: {
      const uint16_t conn = event->enc_change.conn_handle;
      bool ok = event->enc_change.status == 0 && ble_gap_conn_find(conn, &desc) == 0;
      if (ok && !jmgo_hid_pairing) {
        bool known = false;
        for (int i = 0; i < jmgo_hid_known_count; i++)
          known |= ble_addr_cmp(&jmgo_hid_known[i], &desc.peer_id_addr) == 0;
        if (!known) {
          ESP_LOGW("jmgo", "Rejected an unknown Bluetooth host (not in pairing mode)");
          ble_gap_unpair(&desc.peer_id_addr);
          ok = false;
        }
      }
      if (!ok) {
        ESP_LOGW("jmgo", "Bluetooth host not accepted, status %d", event->enc_change.status);
        ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
        break;
      }
      if (jmgo_hid_pairing.exchange(false)) ESP_LOGI("jmgo", "Bluetooth keyboard paired");
      break;
    }

    case BLE_GAP_EVENT_SUBSCRIBE:
      if (event->subscribe.attr_handle == jmgo_hid_report_handle) {
        jmgo_hid_ready = event->subscribe.cur_notify != 0;
        ESP_LOGI("jmgo", "Bluetooth keyboard %s", event->subscribe.cur_notify ? "ready" : "not in use");
      }
      break;

    case BLE_GAP_EVENT_REPEAT_PAIRING:
      // The projector forgot us; allow a fresh bond only in pairing mode.
      if (!jmgo_hid_pairing || ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) != 0)
        return BLE_GAP_REPEAT_PAIRING_IGNORE;
      ble_store_util_delete_peer(&desc.peer_id_addr);
      return BLE_GAP_REPEAT_PAIRING_RETRY;

    case BLE_GAP_EVENT_DISCONNECT:
      ESP_LOGI("jmgo", "Bluetooth keyboard disconnected, reason %d", event->disconnect.reason);
      jmgo_hid_ready = false;
      jmgo_hid_conn = BLE_HS_CONN_HANDLE_NONE;
      jmgo_hid_advertise();
      break;

    default:
      break;
  }
  return 0;
}

// Call between nimble_port_init() and starting the host task.
static bool jmgo_hid_setup() {
  ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
  ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_NO_IO;
  ble_hs_cfg.sm_bonding = 1;
  ble_hs_cfg.sm_mitm = 0;
  ble_hs_cfg.sm_sc = 1;
  ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
  ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
  ble_svc_gap_init();
  ble_svc_gatt_init();
  int rc = jmgo_hid_register();
  if (rc != 0) {
    ESP_LOGE("jmgo", "Keyboard GATT registration failed: %d", rc);
    return false;
  }
  ble_svc_gap_device_name_set(JMGO_HID_NAME);
  ble_svc_gap_device_appearance_set(JMGO_HID_APPEARANCE);
  ble_store_config_init();
  return true;
}

// Restart advertising so it picks up a change of pairing mode.
static void jmgo_hid_restart_advertising() {
  if (jmgo_hid_adv_paused) return;
  ble_gap_adv_stop();
  jmgo_hid_advertise();
}

static void jmgo_hid_start_pairing() {
  if (!ble_hs_synced()) {
    ESP_LOGW("jmgo", "Bluetooth is not ready yet");
    return;
  }
  ESP_LOGI("jmgo", "Pairing for 2 minutes: add \"%s\" in the projector's Bluetooth settings", JMGO_HID_NAME);
  jmgo_hid_pairing_start = esphome::millis();
  jmgo_hid_pairing = true;
  uint16_t conn = jmgo_hid_conn;
  if (conn != BLE_HS_CONN_HANDLE_NONE)
    ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);  // DISCONNECT restarts advertising
  else
    jmgo_hid_restart_advertising();
}

// Periodic upkeep: end pairing mode, and re-advertise if that ever stopped.
static void jmgo_hid_tick() {
  if (!ble_hs_synced()) return;
  if (jmgo_hid_pairing && esphome::millis() - jmgo_hid_pairing_start >= JMGO_PAIRING_MS) {
    jmgo_hid_pairing = false;
    ESP_LOGI("jmgo", "Pairing mode ended");
    jmgo_hid_restart_advertising();
  }
  jmgo_hid_advertise();
}

// Press and release one key: a HID modifier bitmask and/or a HID usage code.
static bool jmgo_hid_press(uint8_t modifiers, uint8_t usage) {
  if (!jmgo_hid_ready) return false;
  uint8_t report[8] = {modifiers, 0, usage, 0, 0, 0, 0, 0};
  for (int release = 0; release < 2; release++) {
    if (release) {
      memset(report, 0, sizeof(report));
      esphome::delay(80);
    }
    struct os_mbuf* om = ble_hs_mbuf_from_flat(report, sizeof(report));
    if (om == nullptr || ble_gatts_notify_custom(jmgo_hid_conn, jmgo_hid_report_handle, om) != 0) return false;
  }
  return true;
}
