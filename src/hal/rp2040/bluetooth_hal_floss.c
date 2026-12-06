#include "board_config.h"

// FLOSS Bluetooth for the RM2 (CYW43), or an ESP32 running the HCI bridge (esp32_hci.c). Same
// behaviour as the BTstack backend (bluetooth_hal.c): Switch, SInput and Wii modes, Auto mode's
// host calls, the Wii's reload and standby handling.
#if defined(HOJA_TRANSPORT_BT_DRIVER) && HOJA_BT_USES_FLOSS
#include "hal/bluetooth_hal.h"
#include "utilities/ns2_bt_probe.h"
#include "hal/flash_hal.h"
#include "hal/rp2040/bt_flash_bank.h"
#include "pico/stdlib.h"
#include "pico/rand.h"
#include "hardware/flash.h"
#include "hardware/sync.h"

#include "floss/floss.h"
#include "hal/rp2040/ble_config.h"
#include "input/hover.h"
#include "input_shared_types.h"

#if (HOJA_TRANSPORT_BT_DRIVER == BT_DRIVER_ESP32HCI)
#define BT_HAL_ESP32 1
#include "drivers/bluetooth/esp32_hci.h"
#else
#define BT_HAL_ESP32 0
#include "pico/cyw43_arch.h"
#include "floss_cyw43.h"
#include "hal/rp2040/boot_radio.h"
#endif

#include <string.h>
#include <stdio.h>

#include "hal/rp2040/boot_update.h"
#include "transport/transport_bt.h"
#include "utilities/settings.h"
#include "utilities/static_config.h"
#include "utilities/tasks.h"
#include "utilities/sysmon.h"
#include "devices/rgb.h"

#include "hal/sys_hal.h"
#include "transport/transport.h"

#include "hoja.h"
#include "cores/cores.h"
#include "cores/core_ns2gc.h"
#include "utilities/crosscore_utils.h"
#include "utilities/autodetect.h"
#include "utilities/boot_timeline.h"

#include "nwii_lib_hid.h"

#if defined(HOJA_TRANSPORT_DONGLE_DRIVER)
#include "transport/transport_dongle.h"
#include "utilities/boot.h"
#include "devices/battery.h"
#include "usb/webusb.h"
#include "dongle.h"
#include "dongle_gamepad.h"
#include "dongle_link.h"
#endif

// Test builds: report timing diagnostics in SInput reports (see _bt_hal_diag_fill)
#ifndef HOJA_BT_FLOSS_DIAG
#define HOJA_BT_FLOSS_DIAG 0
#endif

/***********************************************/
/********* FLOSS platform (HAL) ****************/

uint32_t floss_hal_time_us(void)
{
    return time_us_32();
}

// floss_hid_set_input() is the only call that may come from elsewhere; a spin lock covers both cores
static spin_lock_t *_floss_lock = NULL;

uint32_t floss_hal_critical_enter(void)
{
    if (_floss_lock)
        return spin_lock_blocking(_floss_lock);
    return save_and_disable_interrupts();
}

void floss_hal_critical_exit(uint32_t state)
{
    if (_floss_lock)
        spin_unlock(_floss_lock, state);
    else
        restore_interrupts(state);
}

void floss_hal_random(uint8_t *buf, size_t len)
{
    while (len)
    {
        uint32_t r = get_rand_32();
        size_t n = len < 4 ? len : 4;
        memcpy(buf, &r, n);
        buf += n;
        len -= n;
    }
}

void floss_hal_log_write(const char *text, size_t len)
{
#if HOJA_BT_LOGGING_DEBUG || (BT_HAL_ESP32 && ESP32_HCI_CONSOLE)
    printf("%.*s", (int)len, text);
#else
    (void)text;
    (void)len;
#endif
}

void floss_hal_debug_pin(uint8_t pin, bool level)
{
    (void)pin;
    (void)level;
}

// Pairing storage: FLOSS's small key/value store, one image in the first sector of the Bluetooth
// flash bank, mirrored in RAM. Only written when a pairing completes or a key changes.
#define BT_STORE_MAGIC      0x53534C46u // "FLSS"
#define BT_STORE_VERSION    1u
#define BT_STORE_ENTRIES    16u
#define BT_STORE_VALUE_MAX  64u
#define BT_STORE_OFFSET     BT_FLASH_BANK_OFFSET
// The other core's time to stop for a write; a busy core fails the write (FLOSS_ERR_IO)
#define BT_STORE_LOCKOUT_MS 100u

typedef struct
{
    uint16_t key;
    uint8_t used;
    uint8_t len;
    uint8_t value[BT_STORE_VALUE_MAX];
} bt_store_entry_s;

typedef struct
{
    uint32_t magic;
    uint16_t version;
    uint16_t entry_count;
    uint32_t checksum; // FNV-1a over entries
    uint32_t reserved;
    bt_store_entry_s entries[BT_STORE_ENTRIES];
} bt_store_image_s;

#define BT_STORE_IMAGE_BYTES     (((sizeof(bt_store_image_s) + FLASH_PAGE_SIZE - 1u) / FLASH_PAGE_SIZE) * FLASH_PAGE_SIZE)

static union
{
    bt_store_image_s img;
    uint8_t raw[BT_STORE_IMAGE_BYTES];
} _bt_store __attribute__((aligned(4)));

static bool _bt_store_loaded = false;

static uint32_t _bt_store_checksum(const bt_store_image_s *img)
{
    const uint8_t *p = (const uint8_t *)img->entries;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < sizeof(img->entries); i++)
        h = (h ^ p[i]) * 16777619u;
    return h;
}

static void _bt_store_load(void)
{
    if (_bt_store_loaded)
        return;
    _bt_store_loaded = true;

    const bt_store_image_s *flash = (const bt_store_image_s *)(XIP_BASE + BT_STORE_OFFSET);
    if (flash->magic == BT_STORE_MAGIC && flash->version == BT_STORE_VERSION &&
        flash->entry_count == BT_STORE_ENTRIES && flash->checksum == _bt_store_checksum(flash))
        memcpy(&_bt_store.img, flash, sizeof(bt_store_image_s));
    else
        memset(&_bt_store, 0, sizeof(_bt_store)); // Blank, or BTstack's data from an older build
}

static floss_err_t _bt_store_commit(void)
{
    _bt_store.img.magic = BT_STORE_MAGIC;
    _bt_store.img.version = BT_STORE_VERSION;
    _bt_store.img.entry_count = BT_STORE_ENTRIES;
    _bt_store.img.checksum = _bt_store_checksum(&_bt_store.img);
    return flash_hal_write_sector(BT_STORE_OFFSET, _bt_store.raw, sizeof(_bt_store.raw), BT_STORE_LOCKOUT_MS)
               ? FLOSS_OK
               : FLOSS_ERR_IO;
}

static bt_store_entry_s *_bt_store_find(uint16_t key)
{
    for (unsigned i = 0; i < BT_STORE_ENTRIES; i++)
    {
        bt_store_entry_s *e = &_bt_store.img.entries[i];
        if (e->used && e->key == key)
            return e;
    }
    return NULL;
}

int floss_hal_store_read(uint16_t key, void *buf, uint16_t len)
{
    _bt_store_load();
    const bt_store_entry_s *e = _bt_store_find(key);
    if (!e)
        return FLOSS_ERR_NOT_FOUND;
    uint16_t n = len < e->len ? len : e->len;
    memcpy(buf, e->value, n);
    return n;
}

floss_err_t floss_hal_store_write(uint16_t key, const void *buf, uint16_t len)
{
    _bt_store_load();
    if (len > BT_STORE_VALUE_MAX || (len && !buf))
        return FLOSS_ERR_INVALID;

    bt_store_entry_s *e = _bt_store_find(key);
    if (e && e->len == len && !memcmp(e->value, buf, len))
        return FLOSS_OK; // Unchanged, spare the flash

    for (unsigned i = 0; !e && i < BT_STORE_ENTRIES; i++)
    {
        if (!_bt_store.img.entries[i].used)
            e = &_bt_store.img.entries[i];
    }
    if (!e)
        return FLOSS_ERR_NOMEM;

    memset(e, 0, sizeof(*e));
    e->key = key;
    e->used = 1;
    e->len = (uint8_t)len;
    if (len)
        memcpy(e->value, buf, len);
    return _bt_store_commit();
}

floss_err_t floss_hal_store_delete(uint16_t key)
{
    _bt_store_load();
    bt_store_entry_s *e = _bt_store_find(key);
    if (!e)
        return FLOSS_OK;
    memset(e, 0, sizeof(*e));
    return _bt_store_commit();
}

#if !BT_HAL_ESP32
// cyw43_arch sets up BTstack's run loop when the radio firmware is enabled. FLOSS runs from the
// transport task instead, so there is nothing to set up.
bool btstack_cyw43_init(async_context_t *context)
{
    (void)context;
    return true;
}

void btstack_cyw43_deinit(async_context_t *context)
{
    (void)context;
}
#endif

/***********************************************/
/********* Timing and limits *******************/

#define BT_HAL_TARGET_POLLING_RATE_MS 8
// SInput: two slot pairs (2.5 ms). Reports cross the air on Bluetooth's 1.25 ms grid, so a whole
// number of slot pairs keeps them evenly spaced (measured: 3.75 ms 76% within 0.3 ms of nominal,
// 4 ms 46%). Measured on a PC (GCU-2, Intel 8087:0AA7, 3 x 30 s each): 2.5 ms 307-317 reports/s
// with ~9% of gaps 8 ms or longer; 3.75 ms 230-232/s with ~13%. A board's build may set another rate.
#ifndef BT_HAL_SINPUT_INTERVAL_US
#if BT_HAL_ESP32
#define BT_HAL_SINPUT_INTERVAL_US ESP32_HCI_REPORT_INTERVAL_MIN_US
#else
#define BT_HAL_SINPUT_INTERVAL_US 2500
#endif
#endif
// The fastest pacing the dongle may ask of us (0: whatever it asks)
#if BT_HAL_ESP32
#define BT_HAL_DONGLE_INTERVAL_MIN_US ESP32_HCI_REPORT_INTERVAL_MIN_US
#else
#define BT_HAL_DONGLE_INTERVAL_MIN_US 0
#endif
// A real Wii Remote reports every 10 ms (a computer), and on every poll once the host puts the link
// in sniff: a Wii sniffs every 5 ms, 200 reports/s. At 10 ms there, one missed poll or two left 19 ms
// and more between reports (measured on a GCU 1 and a Wii, in 34 of 35 seconds), longer than a game's
// 16.7 ms frame.
#define BT_HAL_WII_POLLING_RATE_MS 10
#define BT_HAL_WII_REPORT_MIN_US   5000u
#define BT_HAL_SLOT_US             625u
// Wii reports waiting in the ESP32, whose completions come back late. Measured on a GCU 1 and a Wii,
// taking turns in one run of 44 s each: waits over a 16.7 ms frame 6 with two, none with three.
#define BT_HAL_WII_INFLIGHT        3u

#define BT_HAL_HCI_CHANGE_PACKET_TYPE 0x040F
#define BT_HAL_WII_PACKET_TYPES    0x3316u // DH1 only: the EDR bits forbid

// The Wii's sniff gives one try per 5 ms poll, so each lost packet costs 5 ms, and two in a row read
// as a stick at neutral in a game. Asked for two tries the Wii agrees: measured on a GCU 1, taking
// turns in one run of 52 s each, waits over 12.5 ms 92 with one try and 5 with two, over 16.7 ms 12
// and none. Out of sniff the Wii polls every 30 ms, so the link must never be left there.
#define BT_HAL_WII_SNIFF_ATTEMPT   2u
#define BT_HAL_WII_SNIFF_TIMEOUT   1u
#define BT_HAL_WII_SNIFF_SLOTS_MIN 8u      // Two tries don't fit the ESP32's shorter intervals
#define BT_HAL_WII_SNIFF_WAIT_MS   500u    // After the Wii enters sniff: its setup traffic goes first
#define BT_HAL_WII_SNIFF_STEP_MS   300u    // For a mode change to come through
#define BT_HAL_WII_SNIFF_TRIES     3u      // A session
#define BT_HAL_INBOUND_FIFO_LEN 32

// A paired Wii Remote connects to the console, never the reverse, so keep paging the saved
// Wii until it answers (it may still be booting).
#define BT_HAL_WII_RECONNECT_MS 1000

// Page timeout while reconnecting to a Wii (x 0.625 ms, ~5 s) so retries during a reload stay short
#define BT_HAL_WII_PAGE_TIMEOUT 0x2000

// When a title starts the Wii reloads its system software and every link drops. Real remotes
// reconnect on their own, so after a lost link keep paging for this long before powering off.
#define BT_HAL_WII_LINK_LOST_WINDOW_MS 60000

// A Wii going to standby takes the page at the radio (it switches roles) and then never completes
// the connection. While the Wii reloads for a title, a page has completed within ~3.5 s of the
// role switch; leaving the Homebrew Channel can take longer, so allow 10 s.
#define BT_HAL_WII_PAGE_STALL_MS 10000

// After the Wii closes the HID channels, give a normal disconnect this long before cycling
#define BT_HAL_WII_TEARDOWN_MS 1500

// Quitting or launching a title can also leave the Wii holding the link without taking our
// reports. If no report has gone out for this long, cycle the radio. With several remotes
// connected the Wii can take a second or two to service a link, so this stays well above that.
#define BT_HAL_WII_STALL_MS       6000
#define BT_HAL_WII_STALL_CHECK_MS 500

// The host may be busy setting up another controller and miss our call, and neither the Switch
// nor Windows calls a controller back. Try again a few times, at random gaps so controllers
// turned on together stop colliding.
#define BT_HAL_RECONNECT_TRIES     5
#define BT_HAL_RECONNECT_MIN_MS    1000
#define BT_HAL_RECONNECT_SPREAD_MS 2000

// Auto mode calls each saved host: hosts listen for calls every 1.28 s, so 1.6 s catches each one awake
#define BT_HAL_CALL_PAGE_TIMEOUT   0x0A00 // x 0.625 ms, 1.6 s per host
// Once a host takes the call, its HID channels follow. A Wii in standby takes the call and never
// answers, so the Wii gets less time.
#define BT_HAL_CALL_ANSWER_MS      3000
#define BT_HAL_CALL_ANSWER_WII_MS  1500

// Swift Pair: while SInput pairs, an LE beacon makes a nearby Windows PC offer "Connect". Microsoft
// wants it gone 30 s before pairing ends; the pad sleeps after 5 minutes idle.
#define BT_HAL_SWIFT_PAIR_MS       (3u * 60u * 1000u)
// 100 ms: the shortest a beacon may use before Bluetooth 5.0 (the ESP32's controller)
#define BT_HAL_SWIFT_PAIR_INTERVAL 0x00A0
#define BT_HAL_DEFAULT_PAGE_TIMEOUT 0x6000 // As the BTstack backend

#define BT_HAL_GAP_IAC_GENERAL 0x9E8B33u
#define BT_HAL_NO_HANDLE 0xFFFFu

/***********************************************/
/********* State *******************************/

static core_params_s *_bt_hal_params = NULL;
static const core_hid_device_t *_bt_hal_hid = NULL;

static floss_hid_config_t _hid_cfg;
static uint8_t _hid_record[700];

static bool _bt_stack_up = false;   // The radio comes up once per boot
static bool _config_only = false;   // A wired mode: the radio runs only for BLE config
static bool _config_chord = false;  // Plus + Minus were down at the last look (wired modes)
static bool _bt_mode_ready = false; // A mode is set up (not while the radio runs for the config app alone)
static bool _mode_wii = false;
static bool _mode_sinput = false;
static uint32_t _report_interval_us = BT_HAL_TARGET_POLLING_RATE_MS * 1000;

// Wii mode: the host's sniff interval, between a real remote's two rates
static uint32_t _bt_hal_wii_period(void)
{
    const floss_conn_t *c = floss_hci_conn_by_handle(floss_hid_handle());
    if (!c || c->mode != FLOSS_LINK_MODE_SNIFF)
        return _report_interval_us;

    const uint32_t sniff_us = (uint32_t)c->sniff_interval * BT_HAL_SLOT_US;
    if (sniff_us < BT_HAL_WII_REPORT_MIN_US)
        return BT_HAL_WII_REPORT_MIN_US;
    return (sniff_us < _report_interval_us) ? sniff_us : _report_interval_us;
}

// The report period: the mode's, slowed while BLE config is active (the beacon, or the app
// connected) so LE gets air time
static uint32_t _bt_hal_report_period(void)
{
    const uint32_t period = _mode_wii ? _bt_hal_wii_period() : _report_interval_us;
    if (ble_config_active() && period < BLE_CONFIG_REPORT_INTERVAL_US)
        return BLE_CONFIG_REPORT_INTERVAL_US;
    return period;
}

static volatile bool _connected = false; // HID session up
static bool _pairing_mode = false;
static bool _discoverable = false;

// The address the radio runs with, and a restart (power cycle) waiting to run from the task
static uint8_t _radio_mac[6];
static uint8_t _restart_mac[6];
static bool _restart_pending = false;

// Called from Bluetooth callbacks: the shutdown itself runs from transport_bt_task
static volatile bool _shutdown_pending = false;

typedef struct
{
    uint8_t len;
    uint8_t data[64];
} bt_hal_inbound_report_s;

HOJA_CROSSCORE_FIFO_TYPE(bt_inbound, bt_hal_inbound_report_s, BT_HAL_INBOUND_FIFO_LEN);
static hoja_fifo_bt_inbound_t _bt_inbound_fifo;

// Reports: one per interval, built only when it can leave
static floss_timer_t _report_timer;
static uint32_t _report_deadline_us = 0;
static bool _send_pending = false;

// Switch and SInput reconnect retries
static floss_timer_t _reconnect_timer;
static uint8_t _reconnect_tries = 0;

// The config app with no game connected (see _bt_hal_config_app_poll)
static bool _cfg_hold = false;      // The calls to hosts stop for the app
static bool _cfg_app_alone = false; // The app is (or was, until it left) connected with no game link

// Wii
static floss_timer_t _wii_reconnect_timer;
static floss_timer_t _wii_page_stall_timer;
static floss_timer_t _wii_teardown_timer;
static floss_timer_t _wii_stall_timer;
static uint32_t _wii_link_lost_deadline_ms = 0; // 0 while connected or before the first link
static uint16_t _wii_acl_handle = BT_HAL_NO_HANDLE;
static uint16_t _wii_teardown_handle = BT_HAL_NO_HANDLE;
static uint32_t _wii_last_report_ms = 0;
static bool _wii_radio_cycling = false;

#if BT_HAL_ESP32
// Asking for the better sniff: out of the Wii's, then back in on our terms
typedef enum
{
    WII_SNIFF_IDLE,
    WII_SNIFF_WAIT,     // The Wii entered sniff
    WII_SNIFF_LEAVING,
    WII_SNIFF_ENTERING,
    WII_SNIFF_PLAIN,    // Refused: back to one try
} wii_sniff_t;
static floss_timer_t _wii_sniff_timer;
static wii_sniff_t _wii_sniff = WII_SNIFF_IDLE;
static uint16_t _wii_sniff_slots = 0;
static uint8_t _wii_sniff_tries = 0;
#endif
static volatile bool _wii_stale_link = false;

// Powering off, the Wii only closes the HID channels (as when quitting a title), so reconnecting
// starts as usual. A Wii in standby still accepts a new link but never answers the HID channel
// request, while a reloading Wii refuses it outright until it is ready. That tells them apart: on
// the standby answer, power off like a real remote instead of paging again.
static bool _wii_fresh_acl = false;  // This reconnect attempt brought up a new link
static bool _wii_page_pending = false;
static bool _wii_page_answered = false; // ...and the Wii's radio has taken it

// Auto mode's call to this mode's host: its link, once the host takes the call
static floss_timer_t _call_timer;
static uint16_t _call_handle = BT_HAL_NO_HANDLE;
static floss_timer_t _swift_pair_timer;

static void _bt_hal_mode_setup(core_params_s *params);
static void _bt_hal_restart(void);
static void _bt_hal_restart_as(const uint8_t *mac);
static void _bt_hal_beacon_stop(void);
static void _bt_hal_start_calls(void);
#if defined(HOJA_TRANSPORT_DONGLE_DRIVER)
static void _bt_hal_beacon_remember(void);
static void _bt_hal_beacon_call(void);
#endif
static void _bt_hal_swift_pair_stop(void);

/***********************************************/
/********* Helpers *****************************/

static uint32_t _bt_hal_now_ms(void)
{
    return to_ms_since_boot(get_absolute_time());
}

// HOJA keeps addresses most significant byte first, FLOSS as on the air (least significant first)
static void _bt_hal_addr_from_hoja(const uint8_t *mac, floss_addr_t *out)
{
    for (int i = 0; i < 6; i++)
        out->b[i] = mac[5 - i];
}

static void _bt_hal_addr_to_hoja(const floss_addr_t *addr, uint8_t *mac)
{
    for (int i = 0; i < 6; i++)
        mac[i] = addr->b[5 - i];
}

static inline void _bt_hal_reverse_bytes(const uint8_t *in, uint8_t *out, size_t len)
{
    for (size_t i = 0; i < len; i++)
        out[i] = in[len - 1 - i];
}

/** True when persisted pairing bytes are not blank (0x0000) or erased (0xFFFF…) sentinel. */
static bool _bt_hal_is_stored_identity_valid(const uint8_t *bytes)
{
    if (bytes[0] == 0xFF && bytes[1] == 0xFF)
        return false;
    if (!bytes[0] && !bytes[1])
        return false;
    return true;
}

static bool _bt_hal_is_wii(void)
{
    return core_current_reportformat() == CORE_REPORTFORMAT_WII;
}

// Connectable whenever no host is connected; discoverable when asked. A connected controller
// stops answering searches and pages, like a real one (on a Wii, a connected remote that stayed
// findable stalled pairing another remote, or locked it up).
// This session runs the dongle link (the link profile owns scanning)
static bool _mode_dongle = false;

static void _bt_hal_apply_scan(void)
{
    if (_mode_dongle)
        return;
    // Config only: invisible to Classic, LE carries everything
    if (_config_only)
    {
        floss_gap_set_scan(false, false);
        return;
    }
    if (_connected || _cfg_hold)
        floss_gap_set_scan(false, false);
    else
        floss_gap_set_scan(_discoverable, true);
}

#if BT_HAL_ESP32
// The ESP32's controller answers only the first access code in the list, so while discoverable in
// Wii mode the first place takes turns: the Wii's (its SYNC search) and the general one (a
// computer's, as Dolphin's Sync). Two inquiry scans each (1.28 s apart); both searches last several
// seconds.
#define BT_HAL_WII_IAC_TURN_US 2560000u
static floss_timer_t _wii_iac_timer;
static bool _wii_iac_wii_first = true;
#endif

static void _bt_hal_set_discoverable(bool discoverable)
{
    _discoverable = discoverable;
    _bt_hal_apply_scan();
#if BT_HAL_ESP32
    if (_mode_wii && discoverable)
        floss_timer_start(&_wii_iac_timer, BT_HAL_WII_IAC_TURN_US);
    else
        floss_timer_stop(&_wii_iac_timer);
#endif
}

// A real Wii Remote sends plain 1 Mbit/s packets, and its largest report (27 bytes with the L2CAP
// header) exactly fills a DH1. The controller would pick the faster EDR ones, which need a better
// signal. DM1 stays off: it holds 17 bytes, so a report would take two polls.
static void _bt_hal_wii_packet_types(uint16_t handle)
{
    uint8_t p[4];
    floss_put_le16(&p[0], handle);
    floss_put_le16(&p[2], BT_HAL_WII_PACKET_TYPES);
    floss_hci_cmd(BT_HAL_HCI_CHANGE_PACKET_TYPE, p, sizeof(p), NULL, NULL);
}

static void _bt_hal_write_page_timeout(uint16_t slots)
{
    uint8_t p[2];
    floss_put_le16(p, slots);
    floss_hci_cmd(FLOSS_HCI_WRITE_PAGE_TIMEOUT, p, sizeof(p), NULL, NULL);
}

// The Wii's SYNC search only finds devices listening on the Limited Inquiry Access Code, so in
// Wii mode answer both it and the general code (a computer's search)
static void _bt_hal_wii_write_iac(bool wii_first)
{
    uint8_t p[7];
    p[0] = 2;
    floss_put_le24(&p[1], wii_first ? NWII_HID_INQUIRY_ACCESS_CODE : BT_HAL_GAP_IAC_GENERAL);
    floss_put_le24(&p[4], wii_first ? BT_HAL_GAP_IAC_GENERAL : NWII_HID_INQUIRY_ACCESS_CODE);
    floss_hci_cmd(FLOSS_HCI_WRITE_CURRENT_IAC_LAP, p, sizeof(p), NULL, NULL);
}

#if BT_HAL_ESP32
static void _bt_hal_wii_iac_handler(floss_timer_t *t, void *arg)
{
    (void)arg;
    // Found by a host, or no longer searchable: the turns end until discoverable again
    if (!_mode_wii || !_discoverable || _connected)
        return;
    _wii_iac_wii_first = !_wii_iac_wii_first;
    // The ESP32 takes a new list only as its inquiry scan starts, so pause the scan around it
    floss_gap_set_scan(false, true);
    _bt_hal_wii_write_iac(_wii_iac_wii_first);
    _bt_hal_apply_scan();
    floss_timer_start(t, BT_HAL_WII_IAC_TURN_US);
}
#endif

static void _bt_hal_shutdown(void)
{
#if defined(HOJA_NS2_PROBE_LOG)
    // Who asked (the caller's address, for the map file)
    uint32_t from = (uint32_t)(uintptr_t)__builtin_return_address(0);
    uint8_t note[5] = {2, (uint8_t)from, (uint8_t)(from >> 8), (uint8_t)(from >> 16), (uint8_t)(from >> 24)};
    ns2_bt_probe_record(NS2P_NOTE, note, sizeof(note));
#endif
    _shutdown_pending = true;
}

/***********************************************/
/********* Reports *****************************/

static void _bt_hal_queue_inbound_report(const uint8_t *report, uint16_t len)
{
    if (!report || len == 0)
        return;

    bt_hal_inbound_report_s inbound = {0};
    if (len > sizeof(inbound.data))
        len = sizeof(inbound.data);

    memcpy(inbound.data, report, len);
    inbound.len = (uint8_t)len;
    (void)hoja_fifo_bt_inbound_push(&_bt_inbound_fifo, &inbound);
}

// Output reports, from the interrupt channel or SET_REPORT on control: [report id, data...]
static void _bt_hal_on_output_report(uint8_t report_id, const uint8_t *data, uint16_t len)
{
    uint8_t report[64];
    if (len > sizeof(report) - 1)
        len = sizeof(report) - 1;
    report[0] = report_id;
    memcpy(&report[1], data, len);
    _bt_hal_queue_inbound_report(report, (uint16_t)(len + 1));
}

// The core builds the report at the moment it can leave, as with BTstack's can-send-now
#if HOJA_BT_FLOSS_DIAG
// Timing diagnostics for test builds: SInput input reports carry the send time and link state in
// their reserved bytes, and the report interval steps through _diag_intervals_us.
#define BT_DIAG_OFFSET   47 // reserved_bulk, after the report ID
#define BT_DIAG_STEP_US  15000000u
#ifndef BT_DIAG_INTERVALS
#define BT_DIAG_INTERVALS 8000, 4000, 2000, 1000
#endif
static const uint32_t _diag_intervals_us[] = {BT_DIAG_INTERVALS};
#if defined(BT_DIAG_CLOCK_STEPS)
// Bench: each diagnostic step a clock-lock setting, 0xFFFF for unlocked (reported in byte 1)
static const uint16_t _diag_clock_phases_us[] = {BT_DIAG_CLOCK_STEPS};
#endif

static uint8_t _diag_step = 0;
static uint32_t _diag_step_at_us = 0;
static uint32_t _diag_tick_due_us = 0;
static uint16_t _diag_deferred = 0;
static bool _diag_defer_counted = false;
static uint32_t _diag_task_last_us = 0;
static uint32_t _diag_task_gap_max_us = 0;
static uint32_t _diag_gen_us = 0;      // Building this report
static uint32_t _diag_send_max_us = 0; // Handing reports to the stack, longest since the last report
static uint32_t _diag_poll_max_us = 0; // floss_poll without the report work inside it
static uint32_t _diag_nested_us = 0;   // Report work done inside the current floss_poll

static void _bt_hal_diag_put_us(uint8_t *out, uint32_t us)
{
    floss_put_le16(out, us > 0xFFFFu ? 0xFFFFu : (uint16_t)us);
}

// Radio bus transactions: the diagnostic build links with --wrap for the cyw43 driver's bus
// calls, which counts and times every transaction
static uint32_t _diag_bus_count = 0;
static uint32_t _diag_bus_us = 0;
static uint8_t _diag_send_txn = 0;      // Transactions in the last send
static uint16_t _diag_send_bus_us = 0;  // Their time
static uint8_t _diag_poll_txn_max = 0;  // Most transactions in one poll (without sends)
static uint32_t _diag_nested_txn = 0;   // Transactions of sends inside the current poll

#define BT_DIAG_BUS_BEGIN() uint32_t _bus_t0 = time_us_32()
#define BT_DIAG_BUS_END()   do { _diag_bus_us += time_us_32() - _bus_t0; _diag_bus_count++; } while (0)

#if !BT_HAL_ESP32
int __real_cyw43_read_bytes(void *self, uint32_t fn, uint32_t addr, size_t len, uint8_t *buf);
int __wrap_cyw43_read_bytes(void *self, uint32_t fn, uint32_t addr, size_t len, uint8_t *buf)
{
    BT_DIAG_BUS_BEGIN();
    int r = __real_cyw43_read_bytes(self, fn, addr, len, buf);
    BT_DIAG_BUS_END();
    return r;
}

int __real_cyw43_write_bytes(void *self, uint32_t fn, uint32_t addr, size_t len, const uint8_t *src);
int __wrap_cyw43_write_bytes(void *self, uint32_t fn, uint32_t addr, size_t len, const uint8_t *src)
{
    BT_DIAG_BUS_BEGIN();
    int r = __real_cyw43_write_bytes(self, fn, addr, len, src);
    BT_DIAG_BUS_END();
    return r;
}

uint32_t __real_cyw43_read_reg_u32(void *self, uint32_t fn, uint32_t reg);
uint32_t __wrap_cyw43_read_reg_u32(void *self, uint32_t fn, uint32_t reg)
{
    BT_DIAG_BUS_BEGIN();
    uint32_t r = __real_cyw43_read_reg_u32(self, fn, reg);
    BT_DIAG_BUS_END();
    return r;
}

int __real_cyw43_read_reg_u16(void *self, uint32_t fn, uint32_t reg);
int __wrap_cyw43_read_reg_u16(void *self, uint32_t fn, uint32_t reg)
{
    BT_DIAG_BUS_BEGIN();
    int r = __real_cyw43_read_reg_u16(self, fn, reg);
    BT_DIAG_BUS_END();
    return r;
}

int __real_cyw43_read_reg_u8(void *self, uint32_t fn, uint32_t reg);
int __wrap_cyw43_read_reg_u8(void *self, uint32_t fn, uint32_t reg)
{
    BT_DIAG_BUS_BEGIN();
    int r = __real_cyw43_read_reg_u8(self, fn, reg);
    BT_DIAG_BUS_END();
    return r;
}

int __real_cyw43_write_reg_u32(void *self, uint32_t fn, uint32_t reg, uint32_t val);
int __wrap_cyw43_write_reg_u32(void *self, uint32_t fn, uint32_t reg, uint32_t val)
{
    BT_DIAG_BUS_BEGIN();
    int r = __real_cyw43_write_reg_u32(self, fn, reg, val);
    BT_DIAG_BUS_END();
    return r;
}

int __real_cyw43_write_reg_u16(void *self, uint32_t fn, uint32_t reg, uint16_t val);
int __wrap_cyw43_write_reg_u16(void *self, uint32_t fn, uint32_t reg, uint16_t val)
{
    BT_DIAG_BUS_BEGIN();
    int r = __real_cyw43_write_reg_u16(self, fn, reg, val);
    BT_DIAG_BUS_END();
    return r;
}

int __real_cyw43_write_reg_u8(void *self, uint32_t fn, uint32_t reg, uint32_t val);
int __wrap_cyw43_write_reg_u8(void *self, uint32_t fn, uint32_t reg, uint32_t val)
{
    BT_DIAG_BUS_BEGIN();
    int r = __real_cyw43_write_reg_u8(self, fn, reg, val);
    BT_DIAG_BUS_END();
    return r;
}
#endif
static uint8_t _diag_max_slots = 0;

// The clock lock's state, shown in the diagnostic report (defined with the lock)
static bool _clock_locked;
static uint32_t _clock_last_rtt_us;

// Max Slots Change: handle(2) max slots(1)
static void _bt_hal_diag_snoop(uint8_t type, bool is_rx, const uint8_t *pkt, uint16_t len, uint32_t t_us)
{
    (void)t_us;
    if (type == FLOSS_PKT_EVT && is_rx && len >= 5 && pkt[0] == FLOSS_EVT_MAX_SLOTS_CHANGE)
        _diag_max_slots = pkt[4];
}

static void _bt_hal_diag_task_name(uint8_t *out, const char *name)
{
    out[0] = (name && name[0]) ? (uint8_t)name[0] : '-';
    out[1] = (name && name[0] && name[1]) ? (uint8_t)name[1] : ' ';
}

static void _bt_hal_diag_fill(uint8_t *data, uint32_t now)
{
    const floss_conn_t *c = floss_hci_conn_by_handle(floss_hid_handle());
    uint32_t late = now - _diag_tick_due_us;
    uint8_t *d = &data[BT_DIAG_OFFSET];
    d[0] = 0xD1;
#if defined(BT_DIAG_CLOCK_STEPS)
    // The step's clock-lock phase in 100 us, 0xFF unlocked (sinput_diag.py groups by this byte)
    d[1] = (_diag_clock_phases_us[_diag_step] == 0xFFFFu) ? 0xFFu : (uint8_t)(_diag_clock_phases_us[_diag_step] / 100u);
#else
    d[1] = (uint8_t)(_report_interval_us / 100u);
#endif
    // Link mode, and bit 7 while the clock lock holds
    d[2] = (uint8_t)((c ? c->mode : 0x7F) | (_clock_locked ? 0x80u : 0u));
    floss_put_le16(&d[3], c ? c->sniff_interval : 0);
    d[5] = c ? (uint8_t)c->inflight : 0xFF;
    d[6] = (uint8_t)floss_hci_acl_credits();
    floss_put_le16(&d[7], late > 0xFFFFu ? 0xFFFFu : (uint16_t)late);
    floss_put_le16(&d[9], _diag_deferred);
#if defined(BT_DIAG_CLOCK_STEPS)
    // The last clock read's round trip (us), in place of the task gap
    floss_put_le16(&d[11], _clock_last_rtt_us > 0xFFFFu ? 0xFFFFu : (uint16_t)_clock_last_rtt_us);
#else
    floss_put_le16(&d[11], _diag_task_gap_max_us > 0xFFFFu ? 0xFFFFu : (uint16_t)_diag_task_gap_max_us);
#endif
    floss_put_le32(&d[13], now);
    _diag_task_gap_max_us = 0;

    // Touchpad bytes (unused on this board): radio bus transactions per send and per poll, the
    // last send's bus time, report timing, and the link's max slots
    const char *n1, *n2;
    uint32_t us1, us2;
    tasks_diag_take_worst(&n1, &us1, &n2, &us2);
    (void)n1;
    (void)us1;
    (void)n2;
    (void)us2;
    uint8_t *t = &data[35];
    t[0] = _diag_send_txn;
    t[1] = _diag_poll_txn_max;
    _bt_hal_diag_put_us(&t[2], _diag_send_bus_us);
    _diag_poll_txn_max = 0;
    _bt_hal_diag_put_us(&t[4], _diag_gen_us);
    _bt_hal_diag_put_us(&t[6], _diag_send_max_us);
    t[8] = _diag_max_slots;
    _bt_hal_diag_put_us(&t[9], _diag_poll_max_us);
    _diag_send_max_us = 0;
    _diag_poll_max_us = 0;
}

// Next interval every BT_DIAG_STEP_US while connected
static void _bt_hal_diag_step(uint32_t now)
{
    if (!_connected)
    {
        _diag_step_at_us = 0;
        return;
    }
    if (!_diag_step_at_us)
    {
        _diag_step = 0;
        _diag_step_at_us = now + BT_DIAG_STEP_US;
        _report_interval_us = _diag_intervals_us[0];
        return;
    }
    if (floss_time_diff(now, _diag_step_at_us) >= 0)
    {
#if defined(BT_DIAG_CLOCK_STEPS)
        _diag_step = (uint8_t)((_diag_step + 1) % FLOSS_ARRAY_SIZE(_diag_clock_phases_us));
        _report_interval_us = _diag_intervals_us[_diag_step % FLOSS_ARRAY_SIZE(_diag_intervals_us)];
#else
        _diag_step = (uint8_t)((_diag_step + 1) % FLOSS_ARRAY_SIZE(_diag_intervals_us));
        _report_interval_us = _diag_intervals_us[_diag_step];
#endif
        _diag_step_at_us = now + BT_DIAG_STEP_US;
    }
}
#endif

static void _bt_hal_try_send(void)
{
    if (!_send_pending || !_connected)
        return;

#if BT_HAL_ESP32
    if (_mode_wii)
    {
        const floss_conn_t *c = floss_hci_conn_by_handle(floss_hid_handle());
        if (c && c->inflight >= BT_HAL_WII_INFLIGHT)
            return;
    }
#endif

    if (!floss_hid_can_send_now())
    {
#if HOJA_BT_FLOSS_DIAG
        if (!_diag_defer_counted)
        {
            _diag_defer_counted = true;
            _diag_deferred++;
        }
#endif
        return;
    }

    _send_pending = false;
    _wii_last_report_ms = _bt_hal_now_ms();

    core_report_s report = {0};
#if HOJA_BT_FLOSS_DIAG
    uint32_t gen_start = time_us_32();
#endif
    if (core_get_generated_report(&report) && report.size >= 1)
    {
#if HOJA_BT_FLOSS_DIAG
        _diag_gen_us = time_us_32() - gen_start;
        _diag_nested_us += _diag_gen_us;
#endif
#if HOJA_BT_FLOSS_DIAG
        _diag_defer_counted = false;
        if (_mode_sinput && report.data[0] == 1 && report.size >= BT_DIAG_OFFSET + 17)
            _bt_hal_diag_fill(report.data, floss_hal_time_us());
#endif
        // Byte 0 is the report ID
#if HOJA_BT_FLOSS_DIAG
        uint32_t send_start = time_us_32();
        uint32_t send_txn0 = _diag_bus_count, send_bus0 = _diag_bus_us;
#endif
        floss_hid_send_input_now(report.data[0], &report.data[1], (uint16_t)(report.size - 1));
#if HOJA_BT_FLOSS_DIAG
        uint32_t send_txn = _diag_bus_count - send_txn0;
        _diag_send_txn = (uint8_t)(send_txn > 255u ? 255u : send_txn);
        _diag_send_bus_us = (uint16_t)(_diag_bus_us - send_bus0);
        _diag_nested_txn += send_txn;
        uint32_t send_us = time_us_32() - send_start;
        _diag_nested_us += send_us;
        if (send_us > _diag_send_max_us)
            _diag_send_max_us = send_us;
#endif
        tasks_mark_sent_isr();

        // Sent from the next pass of the task loop, once the link has room
        _send_pending = report.followup;
    }
}

/***********************************************/
/********* Reports on the link's clock *********/

// SInput on a PC: the host polls every slot pair (1.25 ms) on its clock, the link's, and a report
// waits for the next poll. Timed by our own clock, which drifts against it, a report's moment
// slides across the polls; near one, small timing wobble decides between catching it and the next,
// and reports arrive 1.25 and 3.75 ms apart in turns. So the link clock is read every so often
// (HCI Read Clock) and each report's moment held at one point of the 1.25 ms cycle.
#define BT_HAL_CLOCK_CYCLE_US   1250u   // A slot pair
#define BT_HAL_CLOCK_SYNC_US    250000u // A fresh look at the link clock this often
#define BT_HAL_CLOCK_FIRST_US   20000u  // The first look, once the session is up
#define BT_HAL_CLOCK_SAMPLES    4       // Reads a look; the quickest answer is kept
#define BT_HAL_CLOCK_RTT_MAX_US 1500u   // A slower answer says too little about when the clock was read
#ifndef BT_HAL_CLOCK_PHASE_US
// The report's moment, as a slot of the host's starts: building and handing it to the radio takes
// about 0.5 ms, so it is waiting there well before the next poll (1.25 ms on). Measured on a GCU 2
// and an Intel radio, of 0, 300, 600 and 900 us after the slot starts, 0 kept the most reports on
// the beat (78-83%, against 64-76% unlocked); 600 us lands on the poll and is the worst.
#define BT_HAL_CLOCK_PHASE_US   0u
#endif

static floss_timer_t _clock_timer;
static bool _clock_enabled = true;
static uint32_t _clock_phase_us = BT_HAL_CLOCK_PHASE_US;
static bool _clock_locked = false;
static uint32_t _clock_last_rtt_us = 0;  // The last clock read's round trip (diagnostics)
static uint32_t _clock_cycle_at_us = 0; // A local time one of the host's transmit slots started
static uint8_t _clock_samples = 0;
static uint32_t _clock_issue_us = 0;
static uint32_t _clock_best_rtt_us = 0;
static uint32_t _clock_best_at_us = 0;

static void _bt_hal_clock_read(void);

static void _bt_hal_clock_done(uint16_t handle, uint8_t status, uint32_t clock, uint16_t accuracy, void *user)
{
    (void)handle;
    (void)accuracy;
    (void)user;
    uint32_t now = floss_hal_time_us();
    if (!_connected)
        return;

    uint32_t rtt = now - _clock_issue_us;
    _clock_last_rtt_us = status ? 0xFFFFu : rtt;
    if (status == 0 && rtt < _clock_best_rtt_us)
    {
        // Read somewhere in the round trip: take its middle, and the middle of the clock's 312.5 us
        // tick. The clock counts half slots; its low two bits place it in the slot pair, the host's
        // transmit slot starting at 0.
        uint32_t into = ((clock & 3u) * 625u) / 2u + 156u;
        _clock_best_rtt_us = rtt;
        _clock_best_at_us = _clock_issue_us + rtt / 2u - into;
    }

    if (++_clock_samples < BT_HAL_CLOCK_SAMPLES)
    {
        _bt_hal_clock_read();
        return;
    }
    if (_clock_best_rtt_us <= BT_HAL_CLOCK_RTT_MAX_US)
    {
        _clock_cycle_at_us = _clock_best_at_us;
        _clock_locked = true;
    }
}

static void _bt_hal_clock_read(void)
{
    _clock_issue_us = floss_hal_time_us();
    if (floss_gap_read_clock(floss_hid_handle(), 1, _bt_hal_clock_done, NULL) != FLOSS_OK)
        _clock_samples = BT_HAL_CLOCK_SAMPLES; // Tried again at the next look
}

static void _bt_hal_clock_tick(floss_timer_t *t, void *arg)
{
    (void)arg;
    if (!_connected || !_mode_sinput)
        return;
    floss_timer_start(t, BT_HAL_CLOCK_SYNC_US);
    _clock_samples = 0;
    _clock_best_rtt_us = UINT32_MAX;
    _bt_hal_clock_read();
}

static void _bt_hal_clock_start(void)
{
    _clock_locked = false;
#if !BT_HAL_ESP32
    // Not on the ESP32 bridge: its answers come too late over the link to lock to (~3.5 ms), and its
    // controller runs out of memory after ~355 Read Clocks (22 s into a session) and resets. The host
    // keeps the dead link until its supervision timeout.
    if (_mode_sinput)
        floss_timer_start(&_clock_timer, BT_HAL_CLOCK_FIRST_US);
#endif
}

static void _bt_hal_clock_stop(void)
{
    _clock_locked = false;
    floss_timer_stop(&_clock_timer);
}

// A report deadline moved onto the link's cycle, by at most half a cycle
static uint32_t _bt_hal_clock_align(uint32_t deadline)
{
#if HOJA_BT_FLOSS_DIAG && defined(BT_DIAG_CLOCK_STEPS)
    _clock_enabled = (_diag_clock_phases_us[_diag_step] != 0xFFFFu);
    if (_clock_enabled)
        _clock_phase_us = _diag_clock_phases_us[_diag_step];
#endif
    if (!_clock_locked || !_clock_enabled)
        return deadline;
    int32_t off = (int32_t)(deadline - _clock_cycle_at_us - _clock_phase_us) % (int32_t)BT_HAL_CLOCK_CYCLE_US;
    if (off < 0)
        off += (int32_t)BT_HAL_CLOCK_CYCLE_US;
    if (off > (int32_t)(BT_HAL_CLOCK_CYCLE_US / 2u))
        off -= (int32_t)BT_HAL_CLOCK_CYCLE_US;
    return deadline - (uint32_t)off;
}

// Fixed deadlines so tick latency doesn't stretch the interval
static void _bt_hal_report_tick(floss_timer_t *t, void *arg)
{
    (void)arg;
    if (!_connected)
        return;

    uint32_t now = floss_hal_time_us();
#if HOJA_BT_FLOSS_DIAG
    _diag_tick_due_us = _report_deadline_us;
    _bt_hal_diag_step(now);
#endif
    _report_deadline_us += _bt_hal_report_period();
    if (floss_time_diff(now, _report_deadline_us) >= 0)
    {
        // A whole interval behind, restart from now instead of bursting
        _report_deadline_us = now + _bt_hal_report_period();
    }
    _report_deadline_us = _bt_hal_clock_align(_report_deadline_us);
    floss_timer_start_at(t, _report_deadline_us);

    _send_pending = true;
    _bt_hal_try_send();
}

// While BLE config is active, a host polling every slot pair (SInput's QoS) is asked to poll at
// the config latency instead, and back after: the ESP32's controller otherwise never finds a gap to
// advertise or keep the LE link
static void _bt_hal_ble_config_poll(void)
{
    static bool relaxed = false;
    bool want = ble_config_active() && _connected && _hid_cfg.qos_latency_us &&
                (_hid_cfg.qos_latency_us < BLE_CONFIG_POLL_LATENCY_US);
    if (want == relaxed)
        return;
    uint16_t handle = floss_hid_handle();
    if (handle == BT_HAL_NO_HANDLE)
        return;
    if (floss_gap_qos_setup(handle, want ? BLE_CONFIG_POLL_LATENCY_US : _hid_cfg.qos_latency_us, 0) == FLOSS_OK)
        relaxed = want;
}

static void _bt_hal_report_timer_start(void)
{
    _report_deadline_us = floss_hal_time_us() + _bt_hal_report_period();
    _send_pending = true;
    floss_timer_start_at(&_report_timer, _report_deadline_us);
}

/***********************************************/
/********* Wii link handling *******************/

// A reloading Wii keeps transmitting but stops acknowledging us, so a normal disconnect waits out
// the 30 s LMP response timeout. Restarting our radio drops the link locally at once. The Wii is
// the master, so its own supervision timeout decides when it lets go of the old link; the restart
// keeps paging the Wii until it does.
static void _bt_hal_wii_radio_cycle(void)
{
    if (_wii_radio_cycling)
        return;

    _wii_radio_cycling = true;
    _wii_link_lost_deadline_ms = _bt_hal_now_ms() + BT_HAL_WII_LINK_LOST_WINDOW_MS;
    _bt_hal_restart();
}

static void _bt_hal_wii_page_stall_handler(floss_timer_t *t, void *arg)
{
    (void)t;
    (void)arg;
    if (_wii_page_pending && _wii_page_answered && _wii_link_lost_deadline_ms)
    {
        // Wii is going to standby
        _wii_link_lost_deadline_ms = 0;
        floss_timer_stop(&_wii_reconnect_timer);
        _bt_hal_shutdown();
    }
    _wii_page_pending = false;
}

static void _bt_hal_wii_reconnect_timer_start(void)
{
    floss_timer_start(&_wii_reconnect_timer, BT_HAL_WII_RECONNECT_MS * 1000u);
}

static void _bt_hal_wii_reconnect_handler(floss_timer_t *t, void *arg)
{
    (void)t;
    (void)arg;
    if (_cfg_hold)
        return;
    if (_connected)
        return;

    if (_wii_link_lost_deadline_ms && (int32_t)(_bt_hal_now_ms() - _wii_link_lost_deadline_ms) >= 0)
    {
        // The Wii never came back
        _wii_link_lost_deadline_ms = 0;
        _bt_hal_shutdown();
        return;
    }

    // The last session may still be closing
    if (floss_hid_state() != FLOSS_HID_STATE_IDLE)
    {
        _bt_hal_wii_reconnect_timer_start();
        return;
    }

    _wii_fresh_acl = false;
    if (_wii_link_lost_deadline_ms)
    {
        _wii_page_pending = true;
        _wii_page_answered = false;
        floss_timer_start(&_wii_page_stall_timer, BT_HAL_WII_PAGE_STALL_MS * 1000u);
    }

    floss_addr_t addr;
    _bt_hal_addr_from_hoja(gamepad_config->host_mac_wii, &addr);
    if (floss_hid_connect(&addr) != FLOSS_OK)
        _bt_hal_wii_reconnect_timer_start();
}

static void _bt_hal_wii_teardown_handler(floss_timer_t *t, void *arg)
{
    (void)t;
    (void)arg;
    // Only if that same link is still up; a fresh reconnect may already have replaced it
    if (_wii_teardown_handle != BT_HAL_NO_HANDLE && _wii_teardown_handle == _wii_acl_handle)
        _bt_hal_wii_radio_cycle();
    _wii_teardown_handle = BT_HAL_NO_HANDLE;
}

static void _bt_hal_wii_stall_handler(floss_timer_t *t, void *arg)
{
    (void)arg;
    if (_connected && (_bt_hal_now_ms() - _wii_last_report_ms) > BT_HAL_WII_STALL_MS)
        _bt_hal_wii_radio_cycle();

    floss_timer_start(t, BT_HAL_WII_STALL_CHECK_MS * 1000u);
}

#if BT_HAL_ESP32
static void _bt_hal_wii_sniff_reset(void)
{
    floss_timer_stop(&_wii_sniff_timer);
    _wii_sniff = WII_SNIFF_IDLE;
    _wii_sniff_tries = 0;
}

static void _bt_hal_wii_sniff_go(wii_sniff_t state)
{
    _wii_sniff = state;
    floss_timer_start(&_wii_sniff_timer, BT_HAL_WII_SNIFF_STEP_MS * 1000u);
}

static void _bt_hal_wii_sniff_enter(uint16_t handle)
{
    floss_gap_sniff(handle, _wii_sniff_slots, _wii_sniff_slots, BT_HAL_WII_SNIFF_ATTEMPT, BT_HAL_WII_SNIFF_TIMEOUT);
    _bt_hal_wii_sniff_go(WII_SNIFF_ENTERING);
}

static void _bt_hal_wii_sniff_handler(floss_timer_t *t, void *arg)
{
    (void)t;
    (void)arg;
    const floss_conn_t *c = floss_hci_conn_by_handle(_wii_acl_handle);
    if (!c || !_connected)
    {
        _bt_hal_wii_sniff_reset();
        return;
    }

    switch (_wii_sniff)
    {
        case WII_SNIFF_WAIT:
            floss_gap_sniff_exit(_wii_acl_handle);
            _bt_hal_wii_sniff_go(WII_SNIFF_LEAVING);
            break;

        case WII_SNIFF_LEAVING:
            // Still in the Wii's sniff: refused, or never came through
            if (c->mode == FLOSS_LINK_MODE_SNIFF)
                _wii_sniff = WII_SNIFF_IDLE;
            else
                _bt_hal_wii_sniff_enter(_wii_acl_handle);
            break;

        case WII_SNIFF_ENTERING:
        case WII_SNIFF_PLAIN:
            if (c->mode == FLOSS_LINK_MODE_SNIFF)
            {
                _wii_sniff = WII_SNIFF_IDLE;
                break;
            }
            // Refused, and the link is out of sniff: back in as the Wii had it, until it takes
            floss_gap_sniff(_wii_acl_handle, _wii_sniff_slots, _wii_sniff_slots, 1, 0);
            _bt_hal_wii_sniff_go(WII_SNIFF_PLAIN);
            break;

        default:
            break;
    }
}

// The Wii put the link in sniff
static void _bt_hal_wii_sniff_found(uint16_t interval)
{
    if (interval < BT_HAL_WII_SNIFF_SLOTS_MIN || _wii_sniff_tries >= BT_HAL_WII_SNIFF_TRIES)
        return;
    _wii_sniff_tries++;
    _wii_sniff_slots = interval;
    _wii_sniff = WII_SNIFF_WAIT;
    floss_timer_start(&_wii_sniff_timer, BT_HAL_WII_SNIFF_WAIT_MS * 1000u);
}

static void _bt_hal_wii_sniff_mode_changed(const floss_gap_evt_t *evt)
{
    if (!_mode_wii || !_connected || evt->handle != _wii_acl_handle || evt->status != FLOSS_HCI_SUCCESS)
        return;

    if (evt->mode == FLOSS_LINK_MODE_SNIFF)
    {
        if (_wii_sniff == WII_SNIFF_ENTERING || _wii_sniff == WII_SNIFF_PLAIN)
        {
            // Back in: ours, or the plain one it was refused for
            floss_timer_stop(&_wii_sniff_timer);
            _wii_sniff = WII_SNIFF_IDLE;
        }
        else if (_wii_sniff == WII_SNIFF_IDLE)
        {
            _bt_hal_wii_sniff_found(evt->interval);
        }
        return;
    }

    if (_wii_sniff == WII_SNIFF_LEAVING)
        _bt_hal_wii_sniff_enter(evt->handle);
}
#endif

// When a title starts, the Wii reloads its system software but keeps the link, and its new stack
// addresses L2CAP channels that no longer exist. Drop the stale link and reconnect straight away,
// as a real remote does. The restart runs from the task, outside the stack.
static void _bt_hal_wii_unknown_cid(uint16_t handle, uint16_t cid)
{
    (void)handle;
    (void)cid;
    _wii_stale_link = true;
}

/***********************************************/
/********* Reconnecting ************************/

// Reconnect to the host saved for this mode
static void _bt_hal_reconnect_saved_host(void)
{
    floss_addr_t addr;

    switch (core_current_reportformat())
    {
    default:
    case CORE_REPORTFORMAT_SWPRO:
    {
        if (!_bt_hal_is_stored_identity_valid(switchpair_config->link_key))
        {
            _bt_hal_set_discoverable(true);
            return;
        }

        // The Switch pairs over USB: hand its key to the stack (big-endian in settings, HCI order
        // in the stack)
        _bt_hal_addr_from_hoja(gamepad_config->host_mac_switch, &addr);
        floss_link_key_t key;
        _bt_hal_reverse_bytes(switchpair_config->link_key, key.key, 16);
        key.type = 0x04; // Unauthenticated combination key from P-192

        const floss_bond_t *bond = floss_gap_bond_find(&addr);
        if (!bond || memcmp(bond->key.key, key.key, 16))
            floss_gap_bond_add(&addr, &key);

        floss_hid_connect(&addr);
    }
    break;

    case CORE_REPORTFORMAT_SINPUT:
        // No PC yet: findable, as Switch mode waits for a Switch
        if (!_bt_hal_is_stored_identity_valid(gamepad_config->host_mac_sinput))
        {
            _bt_hal_set_discoverable(true);
            return;
        }
        _bt_hal_addr_from_hoja(gamepad_config->host_mac_sinput, &addr);
        floss_hid_connect(&addr);
        break;

    case CORE_REPORTFORMAT_WII:
        // Stay discoverable either way: the Wii can still SYNC or temporarily connect to us while
        // we page the saved console
        _bt_hal_set_discoverable(true);
        if (_bt_hal_is_stored_identity_valid(gamepad_config->host_mac_wii))
        {
            _bt_hal_addr_from_hoja(gamepad_config->host_mac_wii, &addr);
            floss_hid_connect(&addr);
        }
        break;
    }
}

static void _bt_hal_reconnect_handler(floss_timer_t *t, void *arg)
{
    (void)t;
    (void)arg;
    if (_connected || _pairing_mode || _cfg_hold || floss_hid_state() != FLOSS_HID_STATE_IDLE)
        return;
    _bt_hal_reconnect_saved_host();
}

// After a failed reconnect in Switch or SInput mode (Wii mode has its own)
static void _bt_hal_reconnect_retry(void)
{
    if (_pairing_mode || _cfg_hold || _reconnect_tries >= BT_HAL_RECONNECT_TRIES)
        return;
    _reconnect_tries++;
    floss_timer_start(&_reconnect_timer,
                      (BT_HAL_RECONNECT_MIN_MS + get_rand_32() % BT_HAL_RECONNECT_SPREAD_MS) * 1000u);
}

/***********************************************/
/********* Auto mode host calls ****************/

// Auto calls each saved host in its own mode (autodetect.c keeps the order); the reconnect calls this
// mode's host. Whether it answered goes back to Auto, which moves on to the next host if not.
static void _bt_hal_call_done(bool connected)
{
    floss_timer_stop(&_call_timer);
    _call_handle = BT_HAL_NO_HANDLE;
    BOOT_TIMELINE(TL_PROBE_DONE, connected);
    autodetect_bt_call_result(connected);
}

// The host took the call but its HID channels never came: a Wii in standby, or a host busy elsewhere
static void _bt_hal_call_timeout(floss_timer_t *t, void *arg)
{
    (void)t;
    (void)arg;
    if (!autodetect_bt_calling())
        return;
    if (_call_handle != BT_HAL_NO_HANDLE)
        floss_gap_disconnect(_call_handle, FLOSS_HCI_ERR_REMOTE_USER_TERMINATED);
    _bt_hal_call_done(false);
}

static void _bt_hal_call_link_up(const floss_gap_evt_t *evt)
{
    if (!autodetect_bt_calling())
        return;
    _call_handle = evt->handle;
    floss_timer_start(&_call_timer, (_mode_wii ? BT_HAL_CALL_ANSWER_WII_MS : BT_HAL_CALL_ANSWER_MS) * 1000u);
}

/***********************************************/
/********* HID callbacks ***********************/

static void _bt_hal_on_connected(const floss_addr_t *host)
{
    BOOT_TIMELINE(TL_HOST, core_current_reportformat());
    if (autodetect_bt_calling())
        _bt_hal_call_done(true);
    _bt_hal_beacon_stop();
    floss_timer_stop(&_wii_reconnect_timer);

    uint8_t *addr_location = NULL;
    switch (core_current_reportformat())
    {
    default:
    case CORE_REPORTFORMAT_SWPRO:
        addr_location = gamepad_config->host_mac_switch;
        break;

    case CORE_REPORTFORMAT_SINPUT:
        addr_location = gamepad_config->host_mac_sinput;
        break;

    case CORE_REPORTFORMAT_WII:
        addr_location = gamepad_config->host_mac_wii;
        break;
    }

    uint8_t mac[6];
    _bt_hal_addr_to_hoja(host, mac);
    if (memcmp(mac, addr_location, 6))
    {
        // New address, save
        memcpy(addr_location, mac, 6);
        settings_commit_blocks();
    }

    // Paired or reconnected: from now on a dropped link pages this host again
    if (_bt_hal_is_wii())
        _pairing_mode = false;

    _wii_link_lost_deadline_ms = 0;
    _wii_last_report_ms = _bt_hal_now_ms();
    if (core_current_params()->core_connected)
        core_current_params()->core_connected();

    _connected = true;
    _discoverable = false;
    _bt_hal_apply_scan();
    _bt_hal_swift_pair_stop();
    _bt_hal_report_timer_start();
    _bt_hal_clock_start();
    if (_mode_wii)
        _bt_hal_wii_packet_types(_wii_acl_handle);
#if BT_HAL_ESP32
    // The Wii may already have entered sniff, while the channels opened
    const floss_conn_t *c = floss_hci_conn_by_handle(_wii_acl_handle);
    if (_mode_wii && c && c->mode == FLOSS_LINK_MODE_SNIFF && _wii_sniff == WII_SNIFF_IDLE)
        _bt_hal_wii_sniff_found(c->sniff_interval);
#endif
}

// The HID channels closed. Called once per session: when FLOSS leaves the connected state (the
// host closed the channels, the link may still be up) or when the link drops.
static void _bt_hal_session_closed(void)
{
    if (!_connected)
        return;

    _connected = false;
    _send_pending = false;
    floss_timer_stop(&_report_timer);
#if BT_HAL_ESP32
    _bt_hal_wii_sniff_reset();
#endif
    _bt_hal_clock_stop();

    // Torn down by our own restart: the stack comes back and reconnects
    if (_restart_pending)
        return;

    if (_bt_hal_is_wii() && _bt_hal_is_stored_identity_valid(gamepad_config->host_mac_wii))
    {
        // Likely a title launch; reconnect unless the Wii says it is powering off (handled on
        // the disconnect). When the Wii only closed the HID channels, its restarted stack will
        // not answer on the old link, so drop it and page fresh; if the Wii does not acknowledge
        // the disconnect, restart the radio instead of waiting.
        if (_wii_acl_handle != BT_HAL_NO_HANDLE)
        {
            floss_gap_disconnect(_wii_acl_handle, FLOSS_HCI_ERR_REMOTE_USER_TERMINATED);
            _wii_teardown_handle = _wii_acl_handle;
            floss_timer_start(&_wii_teardown_timer, BT_HAL_WII_TEARDOWN_MS * 1000u);
        }
        _wii_link_lost_deadline_ms = _bt_hal_now_ms() + BT_HAL_WII_LINK_LOST_WINDOW_MS;
        // Findable again while reconnecting, so the Wii can SYNC or connect to us
        _bt_hal_set_discoverable(true);
        _bt_hal_wii_reconnect_timer_start();
        return;
    }

    _bt_hal_apply_scan();
    _bt_hal_shutdown();
}

static void _bt_hal_on_disconnected(uint8_t reason)
{
    (void)reason;
    _bt_hal_session_closed();
}

static void _bt_hal_on_connect_failed(uint8_t reason, uint16_t channel_status)
{
    (void)reason;
    _connected = false;

    // Auto's call to this mode's host: no retries, Auto calls the next one
    if (autodetect_bt_calling())
    {
        _bt_hal_call_done(false);
        return;
    }

    _bt_hal_set_discoverable(true);

    // Reconnecting after a lost link, the Wii took a new link but never answered: it has gone to
    // standby
    if (_bt_hal_is_wii() && _wii_link_lost_deadline_ms && _wii_fresh_acl &&
        channel_status == FLOSS_L2CAP_STATUS_TIMEOUT)
    {
        _wii_link_lost_deadline_ms = 0;
        floss_timer_stop(&_wii_reconnect_timer);
        _bt_hal_shutdown();
        return;
    }

    if (_bt_hal_is_wii() && !_pairing_mode && _bt_hal_is_stored_identity_valid(gamepad_config->host_mac_wii))
        _bt_hal_wii_reconnect_timer_start();
    else if (!_bt_hal_is_wii())
        _bt_hal_reconnect_retry();
}

static const floss_hid_callbacks_t _bt_hal_hid_callbacks = {
    .on_connected = _bt_hal_on_connected,
    .on_disconnected = _bt_hal_on_disconnected,
    .on_output_report = _bt_hal_on_output_report,
    .on_connect_failed = _bt_hal_on_connect_failed,
};

// Wii SYNC pairing is legacy PIN pairing; the PIN is the Wii's address reversed
static uint8_t _bt_hal_pin_handler(const floss_addr_t *peer, uint8_t pin[16])
{
    if (_bt_hal_is_wii())
    {
        uint8_t mac[6];
        _bt_hal_addr_to_hoja(peer, mac);
        nwii_hid_make_pin(mac, pin);
        return NWII_HID_PIN_LEN;
    }
    memcpy(pin, "0000", 4);
    return 4;
}

/***********************************************/
/********* GAP events **************************/

// The dongle: the dongle transport (transport_dongle_*) on a Bluetooth link. We connect
// to the dongle with FLOSS's link profile and open a second, reliable channel; HOJA-LIB-DONGLE
// carries the session, identity, mode following, status and config traffic over them (see
// dongle_link.h). The dongle stores nothing and pairs every time; we remember its address only.
#if defined(HOJA_TRANSPORT_DONGLE_DRIVER)
static floss_link_config_t _link_cfg;
static uint32_t _dongle_link_iv = DONGLE_LINK_INTERVAL_DEFAULT_US; // The pacing the dongle asked for
static bool _dongle_running = false;    // The dongle transport is up (it may be waiting for the link)
static floss_l2cap_chan_t *_dongle_rel = NULL;
static dongle_cfg_gamepad_s _dongle_cfg;

// The dongle's mode, picked up by hoja.c between task passes (transport_dongle_take_mode)
static volatile core_reportformat_t _dongle_mode_request = CORE_REPORTFORMAT_UNDEFINED;

// Config app commands arrive inside floss_poll; they run from the task (some write flash)
#define BT_HAL_DONGLE_CONFIG_RX_LEN 8
typedef struct
{
    uint16_t len;
    uint8_t data[64];
} bt_hal_dongle_config_rx_s;

static bt_hal_dongle_config_rx_s _dongle_config_rx[BT_HAL_DONGLE_CONFIG_RX_LEN];
static uint8_t _dongle_config_rx_head = 0;
static uint8_t _dongle_config_rx_tail = 0;

static dongle_mode_t _bt_hal_dongle_mode_from_format(core_reportformat_t fmt)
{
    switch (fmt)
    {
    case CORE_REPORTFORMAT_SWPRO:    return DONGLE_MODE_SWITCH;
    case CORE_REPORTFORMAT_SINPUT:   return DONGLE_MODE_SINPUT;
    case CORE_REPORTFORMAT_XINPUT:   return DONGLE_MODE_XINPUT;
    case CORE_REPORTFORMAT_SLIPPI:   return DONGLE_MODE_SLIPPI;
    case CORE_REPORTFORMAT_SNES:     return DONGLE_MODE_SNES;
    case CORE_REPORTFORMAT_N64:      return DONGLE_MODE_N64;
    case CORE_REPORTFORMAT_GAMECUBE: return DONGLE_MODE_GAMECUBE;
    default:                         return DONGLE_MODE_SWITCH;
    }
}

// Modes the dongle can present, for following it
static core_reportformat_t _bt_hal_dongle_format_from_mode(dongle_mode_t mode)
{
    switch (mode)
    {
    case DONGLE_MODE_SWITCH:   return CORE_REPORTFORMAT_SWPRO;
    case DONGLE_MODE_SINPUT:   return CORE_REPORTFORMAT_SINPUT;
    case DONGLE_MODE_XINPUT:   return CORE_REPORTFORMAT_XINPUT;
    case DONGLE_MODE_SLIPPI:   return CORE_REPORTFORMAT_SLIPPI;
    case DONGLE_MODE_SNES:     return CORE_REPORTFORMAT_SNES;
    case DONGLE_MODE_N64:      return CORE_REPORTFORMAT_N64;
    case DONGLE_MODE_GAMECUBE: return CORE_REPORTFORMAT_GAMECUBE;
    default:                   return CORE_REPORTFORMAT_UNDEFINED;
    }
}

static void _bt_hal_dongle_fill_cfg(core_params_s *params)
{
    const hoja_config_s *cfg = hoja_config_get();
    const char *dev_maker = (cfg && cfg->device_maker) ? cfg->device_maker : "HHL";
    const char *dev_name = (cfg && cfg->device_name) ? cfg->device_name : NULL;

    memset(&_dongle_cfg, 0, sizeof(_dongle_cfg));
    _dongle_cfg.mode = _bt_hal_dongle_mode_from_format(params->core_report_format);
    const boot_info_s *boot = boot_get_info();
    _dongle_cfg.mode_forced = boot && boot->mode_chosen;
    _dongle_cfg.ns2gc = core_ns2gc_dongle_wanted(params);
    _dongle_cfg.fw_version = FIRMWARE_VERSION_TIMESTAMP;
    _dongle_cfg.evt.rumble = true;
    _dongle_cfg.evt.player_number = true;
    _dongle_cfg.evt.transport_status = true;

    dongle_wake_strcopy(_dongle_cfg.manufacturer, DONGLE_WAKE_MANUFACTURER_LEN, dev_maker);
    if (params->hid_device != NULL)
    {
        _dongle_cfg.vid = params->hid_device->vid;
        _dongle_cfg.pid = params->hid_device->pid;
        dongle_wake_strcopy(_dongle_cfg.name, DONGLE_WAKE_NAME_LEN, params->hid_device->name);
    }
    else if (cfg && (cfg->usb_vid || cfg->usb_pid))
    {
        _dongle_cfg.vid = cfg->usb_vid;
        _dongle_cfg.pid = cfg->usb_pid;
        if (dev_name)
            dongle_wake_strcopy(_dongle_cfg.name, DONGLE_WAKE_NAME_LEN, dev_name);
    }
}

// --- HOJA-LIB-DONGLE hooks ---

uint64_t dongle_api_hook_get_time_us_u64(void)
{
    return time_us_64();
}

uint16_t dongle_api_hook_get_rand_u16(void)
{
    return (uint16_t)(get_rand_32() & 0xFFFFu);
}

bool dongle_api_gamepad_hook_get_inputreport(uint8_t data[64], uint16_t *len, bool *reliable)
{
    core_report_s report = {0};
    if (!core_get_generated_report(&report))
        return false;

    uint16_t n = report.size > 64 ? 64 : report.size;
    memset(data, 0, 64);
    memcpy(data, report.data, n);
    *len = n;
    *reliable = report.reliable;
    return true;
}

void dongle_api_gamepad_hook_set_outputreport(const uint8_t data[64], uint16_t len)
{
    core_report_tunnel_cb(data, len);
}

void dongle_api_gamepad_hook_set_player(uint8_t player_number)
{
    tp_evt_s evt = {
        .evt = TP_EVT_PLAYERLED,
        .evt_playernumber = {.player_number = player_number},
    };
    transport_evt_cb(evt);
}

static void _bt_hal_dongle_notify_connection(bool connected)
{
    tp_evt_s evt = {
        .evt = TP_EVT_CONNECTIONCHANGE,
        .evt_connectionchange = {
            .connection = connected ? TP_CONNECTION_CONNECTED : TP_CONNECTION_DISCONNECTED,
        },
    };
    transport_evt_cb(evt);
}

void dongle_api_gamepad_hook_set_transport(bool connected)
{
    _bt_hal_dongle_notify_connection(connected);
}

void dongle_api_gamepad_hook_set_rumble(uint8_t left, uint8_t right, uint8_t left_brake, uint8_t right_brake)
{
    tp_evt_s evt = {
        .evt = TP_EVT_ERMRUMBLE,
        .evt_ermrumble = {.left = left, .right = right, .leftbrake = left_brake, .rightbrake = right_brake},
    };
    transport_evt_cb(evt);
}

void dongle_api_gamepad_hook_config_rx(const uint8_t data[64], uint16_t len)
{
    uint8_t next = (uint8_t)((_dongle_config_rx_head + 1u) % BT_HAL_DONGLE_CONFIG_RX_LEN);
    if (next == _dongle_config_rx_tail || len == 0 || len > 64)
        return;
    _dongle_config_rx[_dongle_config_rx_head].len = len;
    memcpy(_dongle_config_rx[_dongle_config_rx_head].data, data, len);
    _dongle_config_rx_head = next;
}

// Nothing reads the app's traffic at the dongle (the app closed): a stop in line with the
// commands, so a command sent before it still runs first and one sent after starts the stream again
void dongle_api_gamepad_hook_app_unread(void)
{
    uint8_t next = (uint8_t)((_dongle_config_rx_head + 1u) % BT_HAL_DONGLE_CONFIG_RX_LEN);
    if (next == _dongle_config_rx_tail)
        return;
    _dongle_config_rx[_dongle_config_rx_head].len = 0;
    _dongle_config_rx_head = next;
}

// The dongle lines our reports up with its console sends
void dongle_api_gamepad_hook_shift_reports(int16_t delta_us)
{
    floss_link_shift_phase(delta_us);
}

bool dongle_api_gamepad_hook_mode_request(dongle_mode_t mode)
{
    core_reportformat_t format = _bt_hal_dongle_format_from_mode(mode);
    if (format == CORE_REPORTFORMAT_UNDEFINED)
        return false;
    _dongle_mode_request = format;
    return true;
}

// --- The link ---

// The next live report: the newest input report, trimmed, ready for the tick to publish
static uint8_t _dongle_report[DONGLE_LINK_REPORT_MAX];
static uint16_t _dongle_report_len;
static bool _dongle_have_report = false;

static void _bt_hal_dongle_build(void)
{
    _dongle_have_report = dongle_api_gamepad_link_next_report(_dongle_report, &_dongle_report_len);
}

// Reports are built ahead of their send (building takes 0.2-0.4 ms on the GCU-2): the link's tick
// then only sends, on time, and every report leaves the same age. If the task loop missed that,
// the tick builds it, late.
#define BT_HAL_DONGLE_BUILD_LEAD_US 400
// The task cycle (the input read: buttons, triggers, motion) starts this long before the build, so
// it has finished by then: each report carries input this fresh, read once for it
#define BT_HAL_DONGLE_SAMPLE_LEAD_US 500
static bool _dongle_built = false;
static uint32_t _dongle_sampled_due = 0;

static void _bt_hal_dongle_prebuild(void)
{
    uint32_t due;
    if (!floss_link_next_report_at(&due))
        return;
    if ((due != _dongle_sampled_due) &&
        ((int32_t)(time_us_32() - (due - BT_HAL_DONGLE_BUILD_LEAD_US - BT_HAL_DONGLE_SAMPLE_LEAD_US)) >= 0))
    {
        _dongle_sampled_due = due;
        tasks_mark_frame_isr();
    }
    if (_dongle_built)
        return;
    if ((int32_t)(time_us_32() - (due - BT_HAL_DONGLE_BUILD_LEAD_US)) < 0)
        return;
    _bt_hal_dongle_build();
    _dongle_built = true;
}

static bool _bt_hal_dongle_send_app(void);
static bool _dongle_last_tick_app = false;

// A period this long leaves the air room for a second packet after the report
#define BT_HAL_DONGLE_ROOM_FOR_TWO_US 2500u

// At one report per slot pair each tick sends one packet, so nothing queues behind it in the radio
// (the air has no room for a second): the report built ahead (or now), or, in turn with it, one
// message of the config app's when one is waiting (a reply, or the app's live report). A longer
// period has room for both, so the report goes every tick and the app's packet rides along: the
// config app's live report runs at 125 Hz while the app reads it (the dongle stops it once the app
// closes), and taking turns with it halved a console's reports (a Switch got every second one).
// With no app traffic every tick is a report. The dongle's pacing request applies from the next period.
static void _bt_hal_dongle_tick(void)
{
    const bool room = (_link_cfg.report_interval_us >= BT_HAL_DONGLE_ROOM_FOR_TWO_US);
    bool app = false;
    if (room || !_dongle_last_tick_app || !dongle_api_gamepad_adopted())
        app = _bt_hal_dongle_send_app();
    _dongle_last_tick_app = app && !room;

    if (!app || room)
    {
        if (!_dongle_built)
            _bt_hal_dongle_build();
        if (_dongle_have_report)
        {
            floss_link_set_input(DONGLE_LINK_IN_REPORT, _dongle_report, (uint8_t)_dongle_report_len);
            // Counted only: the next cycle starts ahead of the next build (_bt_hal_dongle_prebuild)
            tasks_mark_sent();
        }
    }
    _dongle_built = false; // a report built for an app tick is dropped; the next one is fresh
    _dongle_have_report = false;

    uint16_t iv = dongle_api_gamepad_link_interval_us();
    if (iv)
        _dongle_link_iv = (iv < BT_HAL_DONGLE_INTERVAL_MIN_US) ? BT_HAL_DONGLE_INTERVAL_MIN_US : iv;
    // The config app connected over BLE slows the link, leaving its LE link air time
    _link_cfg.report_interval_us = (ble_config_active() && _dongle_link_iv < BLE_CONFIG_REPORT_INTERVAL_US)
                                       ? BLE_CONFIG_REPORT_INTERVAL_US
                                       : _dongle_link_iv;
}

static void _bt_hal_dongle_rel_open(floss_l2cap_chan_t *ch, uint16_t status)
{
    if (ch != _dongle_rel)
        return;
    if (status != 0)
    {
        // No reliable channel, no session: drop the link, it connects again
        _dongle_rel = NULL;
        floss_gap_disconnect(ch->handle, FLOSS_HCI_ERR_REMOTE_USER_TERMINATED);
        return;
    }
    dongle_api_gamepad_link_set_up(true);
}

static void _bt_hal_dongle_rel_close(floss_l2cap_chan_t *ch)
{
    if (ch != _dongle_rel)
        return;
    _dongle_rel = NULL;
    dongle_api_gamepad_link_set_up(false);
    _bt_hal_dongle_notify_connection(false);
}

static void _bt_hal_dongle_rel_data(floss_l2cap_chan_t *ch, const uint8_t *data, uint16_t len)
{
    if (ch == _dongle_rel)
        dongle_api_gamepad_link_rx_msg(data, len);
}

static const floss_l2cap_ops_t _bt_hal_dongle_rel_ops = {
    .on_open = _bt_hal_dongle_rel_open,
    .on_close = _bt_hal_dongle_rel_close,
    .on_data = _bt_hal_dongle_rel_data,
};

static void _bt_hal_dongle_connected(const floss_addr_t *peer)
{
    // Auto mode: a dongle answered, so this is the mode
    BOOT_TIMELINE(TL_DONGLE, 0);
    autodetect_dongle_found();

    const floss_conn_t *conn = floss_hci_conn_by_addr(peer);
    if (!conn || floss_l2cap_connect(conn->handle, DONGLE_LINK_PSM_RELIABLE, &_bt_hal_dongle_rel_ops, NULL,
                                     FLOSS_SEC_ENCRYPTED, &_dongle_rel) != FLOSS_OK)
    {
        _dongle_rel = NULL;
        if (conn)
            floss_gap_disconnect(conn->handle, FLOSS_HCI_ERR_REMOTE_USER_TERMINATED);
    }
}

static void _bt_hal_dongle_disconnected(uint8_t reason)
{
    (void)reason; // The link connects again by itself
    if (_dongle_rel)
    {
        _dongle_rel = NULL;
        dongle_api_gamepad_link_set_up(false);
        _bt_hal_dongle_notify_connection(false);
    }
}

static void _bt_hal_dongle_output(uint8_t report_id, const uint8_t *data, uint8_t len)
{
    if (report_id == DONGLE_LINK_OUT_STATUS)
        dongle_api_gamepad_link_rx_status(data, len);
}

static const floss_link_callbacks_t _bt_hal_dongle_callbacks = {
    .on_connected = _bt_hal_dongle_connected,
    .on_disconnected = _bt_hal_dongle_disconnected,
    .on_output = _bt_hal_dongle_output,
    .on_report_tick = _bt_hal_dongle_tick,
};

static bool _bt_hal_dongle_link_up(void)
{
    return _dongle_rel != NULL;
}

static bool _bt_hal_dongle_apply(void)
{
    _bt_hal_beacon_remember();
    floss_link_config_defaults(&_link_cfg, FLOSS_LINK_ROLE_PAD, FLOSS_LINK_CLASSIC);
    _link_cfg.name = _bt_hal_hid ? _bt_hal_hid->name : "HOJA Gamepad";
    _link_cfg.peer_name = DONGLE_LINK_NAME;
    _link_cfg.classic_pad_connects = true; // We find the dongle and run the link
    _link_cfg.classic_store_keys = false;  // It pairs every time; we remember its address only
    // Only pairing makes a new dongle the remembered one
    _link_cfg.classic_remember_peer = _pairing_mode;
    _link_cfg.report_interval_us = DONGLE_LINK_INTERVAL_DEFAULT_US;
    _dongle_link_iv = DONGLE_LINK_INTERVAL_DEFAULT_US;
    // The radio reports delivered packets two at a time, 3-8 ms late: room for that many, so
    // reports go to the radio one per period and are never held back and sent in pairs. The dongle
    // sees a report waiting in our radio (after a resend) and moves our clock a period on.
    _link_cfg.max_inflight = 4;
    // A dongle that is on answers a page within ~160 ms: give up on the remembered one quickly and
    // search for any other (Auto mode only looks for a dongle for a few seconds at power-up)
    _link_cfg.classic_page_timeout_ms = 1280;
    if (floss_link_init(&_link_cfg, &_bt_hal_dongle_callbacks) != FLOSS_OK)
        return false;
    _bt_hal_beacon_call();
    return true;
}

// One app packet for this tick: a reliable message (our identity, reports that must arrive, config
// replies) first, else the app's live report. False when there is none (or no room).
static bool _bt_hal_dongle_send_app(void)
{
    uint8_t msg[DONGLE_LINK_MSG_MAX];
    uint16_t len;
    if (_dongle_rel && _dongle_rel->state == FLOSS_L2CAP_OPEN && dongle_api_gamepad_link_peek_msg(msg, &len))
    {
        if (floss_l2cap_send(_dongle_rel, msg, len) != FLOSS_OK)
            return false;
        dongle_api_gamepad_link_msg_sent();
        return true;
    }
    if (dongle_api_gamepad_link_take_bulk(msg, &len))
    {
        floss_link_set_input(DONGLE_LINK_IN_BULK, msg, (uint8_t)len);
        return true;
    }
    return false;
}

// Config replies queue in the dongle library; a big block may fill it, so keep the radio going
#define BT_HAL_DONGLE_CONFIG_SEND_WAIT_US 200000

static bool _bt_hal_dongle_sink_send(const uint8_t *data, uint16_t size)
{
    uint64_t until = time_us_64() + BT_HAL_DONGLE_CONFIG_SEND_WAIT_US;
    while (!dongle_api_gamepad_config_send(data, size))
    {
        if (time_us_64() > until || !_bt_hal_dongle_link_up())
            return false;
        floss_poll(); // the link's ticks send the queued replies
    }
    return true;
}

static bool _bt_hal_dongle_sink_send_input(const uint8_t *data, uint16_t size)
{
    dongle_api_gamepad_bulk_send(data, size);
    return true;
}

static bool _bt_hal_dongle_sink_ready(int timeout_ms)
{
    (void)timeout_ms;
    return dongle_api_gamepad_adopted();
}

static const webusb_sink_s _bt_hal_dongle_webusb_sink = {
    .send = _bt_hal_dongle_sink_send,
    .send_input = _bt_hal_dongle_sink_send_input,
    .ready = _bt_hal_dongle_sink_ready,
};

static void _bt_hal_dongle_task(uint64_t timestamp)
{
    // The app's next command once the replies to the last one are out: answering never waits for
    // room (that would stall the task loop, and the inputs with it)
    while (_dongle_config_rx_tail != _dongle_config_rx_head && !dongle_api_gamepad_config_pending())
    {
        bt_hal_dongle_config_rx_s *rx = &_dongle_config_rx[_dongle_config_rx_tail];
        if (rx->len)
            webusb_command_handler(rx->data, rx->len);
        else
            webusb_stream_stop();
        _dongle_config_rx_tail = (uint8_t)((_dongle_config_rx_tail + 1u) % BT_HAL_DONGLE_CONFIG_RX_LEN);
    }
    webusb_send_rawinput(timestamp);
}
#endif

// --- Config app without a game ---

// While the config app's beacon is open, or the app is connected, and no game is, the radio is the
// app's: the calls to hosts stop (the saved host, Auto's next call after the one in flight, the
// dongle search) and Classic stays out of sight. The app leaving ends the session as a host's disconnect
// does: power off. A beacon nobody answered gives the hosts their turn again. A game link already up
// is never touched (the app's link takes a gentler pace beside it), and pairing mode stays findable.

static bool _bt_hal_game_link(void)
{
#if defined(HOJA_TRANSPORT_DONGLE_DRIVER)
    if (_mode_dongle)
        return _bt_hal_dongle_link_up();
#endif
    return _connected;
}

// Call this mode's saved host, as the radio coming up does
static void _bt_hal_connect_resume(void)
{
    if (floss_hid_state() != FLOSS_HID_STATE_IDLE)
        return;
    _reconnect_tries = 0;
    if (autodetect_bt_calling())
        BOOT_TIMELINE(TL_PAGE, core_current_reportformat());
    _bt_hal_reconnect_saved_host();
}

// Stop calling hosts for the app, or carry on once it no longer needs the air
static void _bt_hal_config_hold(bool hold)
{
    if (hold == _cfg_hold)
        return;
    _cfg_hold = hold;

#if defined(HOJA_TRANSPORT_DONGLE_DRIVER)
    if (_mode_dongle)
    {
        floss_link_hold(hold);
        return;
    }
#endif

    _bt_hal_apply_scan();
    if (hold)
    {
        floss_timer_stop(&_reconnect_timer);
        floss_timer_stop(&_wii_reconnect_timer);
        floss_timer_stop(&_wii_page_stall_timer);
        _wii_page_pending = false;
        // Still calling: cancel it. A host that has answered finishes connecting, and the game link
        // it brings ends the hold.
        if ((floss_hid_state() == FLOSS_HID_STATE_CONNECTING) && (floss_hid_handle() == BT_HAL_NO_HANDLE))
            floss_hid_disconnect();
        return;
    }

    // Connected meanwhile, or powering off because the app left
    if (!_connected && !_shutdown_pending)
        _bt_hal_connect_resume();
}

// The app alone, then gone: power off. A drop in the middle of an update isn't the app leaving (the
// beacon opens again and the update carries on).
static void _bt_hal_config_app_left(bool game)
{
    if (game)
        _cfg_app_alone = false;
    else if (ble_config_connected())
        _cfg_app_alone = true;
    else if (_cfg_app_alone && !boot_update_active())
    {
        _cfg_app_alone = false;
        _bt_hal_shutdown();
    }
    rgb_set_app_link(_cfg_app_alone && ble_config_connected());
}

// Once a pass, from the task: what the app's presence means for the game link, Auto and the radio
static void _bt_hal_config_app_poll(void)
{
    // A wired mode's radio is the app's alone. Settled, the game is on the cable; while Auto still
    // checks USB nothing is, and the app stands in for a wireless session as anywhere else.
    const bool game = _config_only ? !autodetect_pending() : _bt_hal_game_link();
    const bool app_alone = ble_config_active() && !game;

    // A game link on this radio keeps its air time; a wired game doesn't share it
    ble_config_set_game_link(!_config_only && game);

    // Start + Select while Auto is still looking: the app is the session. On battery Auto settles on
    // SInput now, before the app connects, and the beacon opens again once the radio is back in that
    // mode. Otherwise Auto waits: its next step would restart the radio under the app.
    if (app_alone && !ble_config_connected() && autodetect_settle_for_app())
        ble_config_reopen_beacon();
    autodetect_pause(app_alone);

    _bt_hal_config_hold(app_alone && !_config_only && !_pairing_mode);
    _bt_hal_config_app_left(game);
}

// Microsoft's beacon for a device that pairs over BR/EDR: vendor 0x0006, beacon 0x03, sub scenario
// 0x01, a reserved RSSI byte, our BR/EDR address and class of device. The name goes in the same
// advert (Windows doesn't send scan requests).
//
// The beacon comes from our random static address and has no Flags. Linux (BlueZ) merges an LE
// device at our public address with the BR/EDR one and, from 5.74, ignores non-connectable
// sightings when choosing how to pair: it then pairs over LE, which fails. Windows reads the
// BR/EDR address from the payload, so it doesn't need the two to match.
static void _bt_hal_swift_pair_start(void)
{
    uint8_t ms[14] = {0x06, 0x00, 0x03, 0x01, 0x80};
    floss_addr_t addr;
    _bt_hal_addr_from_hoja(_radio_mac, &addr);
    memcpy(&ms[5], addr.b, 6); // Wire order, least significant byte first
    floss_put_le24(&ms[11], _hid_cfg.class_of_device);

    floss_le_ad_t ad;
    floss_le_ad_init(&ad);
    floss_le_ad_add(&ad, FLOSS_AD_MANUFACTURER, ms, sizeof(ms));
    floss_le_ad_name(&ad, _bt_hal_hid->name);

    floss_le_adv_params_t p;
    floss_le_adv_params_defaults(&p);
    p.interval_min = BT_HAL_SWIFT_PAIR_INTERVAL;
    p.interval_max = BT_HAL_SWIFT_PAIR_INTERVAL;
    p.own_addr_type = FLOSS_LE_ADDR_RANDOM;
    p.non_connectable = true;
    floss_le_adv_set_params(&p);
    floss_le_adv_set_data(ad.data, ad.len);
    floss_le_adv_start();
    floss_timer_start(&_swift_pair_timer, BT_HAL_SWIFT_PAIR_MS * 1000u);
}

#if defined(HOJA_NS2_BLE_PROBE) && HOJA_NS2_BLE_PROBE
// Bench: a connectable LE advert as a Pro Controller 2 (Nintendo 0x0553, product 0x2069, in the form
// a Joy-Con 2 advertises), to see what a Switch 2 does with a radio that has no 2M PHY. FLOSS asks
// for nothing on the link itself, so everything on it comes from the console.
static void _bt_hal_ns2_ble_probe_event(const floss_le_evt_t *evt, void *user)
{
    (void)user;
    uint8_t e[11] = {(uint8_t)evt->type, evt->status, (uint8_t)evt->handle, (uint8_t)(evt->handle >> 8),
                     evt->tx_phy, evt->rx_phy, (uint8_t)evt->interval, (uint8_t)(evt->interval >> 8),
                     (uint8_t)evt->mtu, (uint8_t)(evt->mtu >> 8), evt->level};
    ns2_bt_probe_record(NS2P_LE_EVT, e, sizeof(e));
    ns2_bt_probe_le_event(evt);
}

static void _bt_hal_ns2_ble_probe_start(void)
{
    static const uint8_t ms[26] = {
        0x53, 0x05,             // Nintendo
        0x01, 0x00, 0x03,
        0x7E, 0x05, 0x69, 0x20, // 057E:2069
        0x00, 0x01,
        0x00,                   // Not waking a console
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x0F,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    floss_le_ad_t ad;
    floss_le_ad_init(&ad);
    floss_le_ad_flags(&ad, FLOSS_AD_FLAG_GENERAL_DISC | FLOSS_AD_FLAG_NO_BREDR);
    floss_le_ad_add(&ad, FLOSS_AD_MANUFACTURER, ms, sizeof(ms));

    // Paired over USB: reconnect to that console as the paired controller instead
    uint8_t reconnect[31];
    uint8_t reconnect_len = ns2_bt_probe_reconnect_setup(_bt_hal_params->transport_dev_mac, reconnect);

    floss_le_link_policy_t policy;
    floss_le_link_policy_defaults(&policy);
    policy.prefer_2m_phy = false;
    policy.update_delay_us = 0;
    floss_le_set_link_policy(&policy);

    floss_le_adv_params_t p;
    floss_le_adv_params_defaults(&p);
    p.interval_min = 0x30;
    p.interval_max = 0x30;
    p.own_addr_type = FLOSS_LE_ADDR_PUBLIC;
    // Channel 37 only, so a sniffer listening there can't miss the console's connect request
    p.channel_map = 0x01;
    uint8_t note[5] = {1};
    note[1] = (uint8_t)floss_le_adv_set_params(&p);
    note[2] = reconnect_len ? (uint8_t)floss_le_adv_set_data(reconnect, reconnect_len)
                            : (uint8_t)floss_le_adv_set_data(ad.data, ad.len);
    note[3] = (uint8_t)floss_le_adv_start();
    note[4] = reconnect_len;
    ns2_bt_probe_record(NS2P_NOTE, note, sizeof(note));

    static bool listening = false;
    if (!listening)
    {
        listening = true;
        floss_le_add_listener(_bt_hal_ns2_ble_probe_event, NULL);
    }
}
#endif

static void _bt_hal_swift_pair_stop(void)
{
    floss_timer_stop(&_swift_pair_timer);
    floss_le_adv_stop();
}

static void _bt_hal_swift_pair_timeout(floss_timer_t *t, void *arg)
{
    (void)t;
    (void)arg;
    floss_le_adv_stop();
}

#if defined(HOJA_TRANSPORT_DONGLE_DRIVER)
// A wireless start listens for a free dongle's beacon (dongle_link.h) once the radio is up, before it
// calls any host or pairs: one heard is called instead. The listen hears a beacon twice; the calls then have the radio to
// themselves (listening on behind them slowed them, and once made the last host miss its call).
#define BT_HAL_BEACON_LISTEN_US   120000u
#define BT_HAL_BEACON_SCAN_WINDOW 0x0030 // 30 ms, scanning all the time

static floss_timer_t _beacon_timer;
static floss_addr_t _beacon_addr;
static bool _beacon_new = false;   // Heard from a dongle we don't remember: called at the link start
static bool _beacon_taken = false; // This boot's dongle came from a beacon: the link calls it, no search

// Ours is taken the moment it's heard. Otherwise the strongest other free dongle heard during the
// listen is, at its end, as the search before it took the strongest that answered. Pairing picks a
// dongle afresh: the strongest heard, ours or not.
static floss_addr_t _beacon_other;
static int8_t _beacon_other_rssi;
static bool _beacon_other_heard = false;

static void _bt_hal_beacon_take(const floss_addr_t *addr, bool ours)
{
    BOOT_TIMELINE(TL_BEACON, ours);
    _bt_hal_beacon_stop();
    _beacon_addr = *addr;
    _beacon_new = !ours;
    _beacon_taken = true;
    // A host above the dongle in Auto's boot order is called first; the dongle waits its turn
    if (!autodetect_dongle_heard())
        _bt_hal_start_calls();
}

static void _bt_hal_beacon_stop(void)
{
    floss_timer_stop(&_beacon_timer);
    if (floss_le_scanning())
        floss_le_scan_stop();
}

static void _bt_hal_beacon_report(const floss_le_adv_report_t *report, void *user)
{
    (void)user;
    if (!autodetect_dongle_listen())
    {
        _bt_hal_beacon_stop();
        return;
    }

    uint8_t len = 0;
    const uint8_t *m = floss_le_ad_find(report->data, report->len, 0xFF, &len);
    if (!m || (len < DONGLE_LINK_BEACON_DATA_LEN) ||
        (m[0] != (DONGLE_LINK_BEACON_COMPANY & 0xFF)) || (m[1] != (DONGLE_LINK_BEACON_COMPANY >> 8)) ||
        (m[2] != DONGLE_LINK_BEACON_MAGIC0) || (m[3] != DONGLE_LINK_BEACON_MAGIC1) ||
        (m[4] != DONGLE_LINK_BEACON_VERSION))
        return;

    floss_addr_t addr;
    memcpy(addr.b, &m[5], 6);
    floss_addr_t known;
    if (!_pairing_mode && floss_link_stored_peer(FLOSS_LINK_CLASSIC, &known) && floss_addr_eq(&known, &addr))
    {
        _bt_hal_beacon_take(&addr, true);
        return;
    }
    if (!_beacon_other_heard || (report->rssi > _beacon_other_rssi))
    {
        _beacon_other = addr;
        _beacon_other_rssi = report->rssi;
        _beacon_other_heard = true;
    }
}

static bool _bt_hal_beacon_scan(uint16_t window, uint16_t interval)
{
    if (floss_le_scanning())
        floss_le_scan_stop();
    floss_le_scan_params_t p;
    floss_le_scan_params_defaults(&p);
    p.window = window;
    p.interval = interval;
    p.active = false;
    return floss_le_scan_start(&p, _bt_hal_beacon_report, NULL) == FLOSS_OK;
}

static void _bt_hal_beacon_listened(floss_timer_t *t, void *arg)
{
    (void)t;
    (void)arg;
    if (_beacon_other_heard && autodetect_dongle_listen())
    {
        floss_addr_t known;
        const bool ours =
            floss_link_stored_peer(FLOSS_LINK_CLASSIC, &known) && floss_addr_eq(&known, &_beacon_other);
        _bt_hal_beacon_take(&_beacon_other, ours);
        return;
    }
    _bt_hal_beacon_stop();
    autodetect_dongle_listen_end();
    _bt_hal_start_calls();
}

// Once per boot. True when the host calls wait for it.
static bool _bt_hal_beacon_listen(void)
{
    static bool listened = false;
    if (listened || !autodetect_dongle_listen())
        return false;
    _beacon_other_heard = false;
    if (!_bt_hal_beacon_scan(BT_HAL_BEACON_SCAN_WINDOW, BT_HAL_BEACON_SCAN_WINDOW))
        return false;
    listened = true;
    floss_timer_start(&_beacon_timer, BT_HAL_BEACON_LISTEN_US);
    return true;
}

// The link calls the dongle whose beacon was heard first. Pairing makes a new one the remembered
// dongle (before the link starts); otherwise it is called for this session only (after).
static void _bt_hal_beacon_remember(void)
{
    if (_beacon_new && _pairing_mode)
    {
        floss_link_remember_peer(FLOSS_LINK_CLASSIC, &_beacon_addr);
        _beacon_new = false;
    }
}

static void _bt_hal_beacon_call(void)
{
    if (_beacon_new)
        floss_link_call_first(&_beacon_addr);
    _beacon_new = false;
}
#else
static bool _beacon_taken = false;

static void _bt_hal_beacon_stop(void)
{
}

static bool _bt_hal_beacon_listen(void)
{
    return false;
}
#endif

// After the listen for a dongle: pairing, or calling the hosts
static void _bt_hal_start_calls(void)
{
#if defined(HOJA_NS2_BLE_PROBE) && HOJA_NS2_BLE_PROBE
    // Bench: only the LE advert, so the console can't take the Classic (Switch 1) path instead
    if (_pairing_mode && !_mode_sinput && !_mode_wii)
    {
#if defined(HOJA_NS2_CYW_SCAN) && HOJA_NS2_CYW_SCAN
        ns2_bt_probe_cyw_scan_start();
#else
        _bt_hal_ns2_ble_probe_start();
#endif
        return;
    }
#endif
    if (_pairing_mode)
    {
        _bt_hal_set_discoverable(true);
        if (_mode_sinput)
            _bt_hal_swift_pair_start();
        return;
    }
    _bt_hal_connect_resume();
}

static void _bt_hal_on_ready(void)
{
    BOOT_TIMELINE(TL_READY, _mode_dongle);
    _wii_radio_cycling = false;

    // Config only: no hosts to call, the beacon is all there is
    if (_config_only)
        return;

    // Dongle mode: the link pages the dongle it remembers, else searches (pairing mode: any dongle,
    // unless one was heard: it calls that one)
    if (_mode_dongle)
    {
        if (_pairing_mode && !_beacon_taken)
            floss_link_pair();
        return;
    }

    if (_bt_mode_ready)
    {
        // Auto gives each host it calls 1.6 s, then calls the next
        uint16_t page_timeout = autodetect_bt_calling() ? BT_HAL_CALL_PAGE_TIMEOUT
                                : _mode_wii             ? BT_HAL_WII_PAGE_TIMEOUT
                                                        : BT_HAL_DEFAULT_PAGE_TIMEOUT;
        _bt_hal_write_page_timeout(page_timeout);
        if (_mode_wii)
        {
#if BT_HAL_ESP32
            _wii_iac_wii_first = true;
#endif
            _bt_hal_wii_write_iac(true);
        }
    }

    if (!_bt_hal_beacon_listen())
        _bt_hal_start_calls();
}

static void _bt_hal_gap_event(const floss_gap_evt_t *evt, void *user)
{
    (void)user;

    switch (evt->type)
    {
    case FLOSS_GAP_EVT_READY:
        _bt_hal_on_ready();
        break;

    case FLOSS_GAP_EVT_ROLE_CHANGE:
        if (_wii_page_pending && evt->status == FLOSS_HCI_SUCCESS)
            _wii_page_answered = true;
        break;

    case FLOSS_GAP_EVT_CONNECTED:
#if defined(HOJA_TRANSPORT_DONGLE_DRIVER)
        // The link only connects to dongles: Auto mode stops looking for hosts once one answers,
        // before the pairing and channels that follow
        if (_mode_dongle)
            autodetect_dongle_found();
#endif
        _bt_hal_call_link_up(evt);
        _wii_page_pending = false;
        floss_timer_stop(&_wii_page_stall_timer);
        _wii_acl_handle = evt->handle;
        _wii_fresh_acl = true;
        if (_mode_wii)
            floss_gap_set_supervision_timeout(evt->handle, NWII_HID_LINK_SUPERVISION_TIMEOUT);
        break;

    case FLOSS_GAP_EVT_CONNECT_FAILED:
        _wii_page_pending = false;
        floss_timer_stop(&_wii_page_stall_timer);
        break;

    case FLOSS_GAP_EVT_DISCONNECTED:
        if (evt->handle == _wii_acl_handle)
            _wii_acl_handle = BT_HAL_NO_HANDLE;
        if (evt->handle == _wii_teardown_handle)
        {
            floss_timer_stop(&_wii_teardown_timer);
            _wii_teardown_handle = BT_HAL_NO_HANDLE;
        }

        // A Wii that is powering off says so; follow it instead of trying to reconnect
        if (_bt_hal_is_wii() && evt->status == FLOSS_HCI_ERR_REMOTE_POWER_OFF)
        {
            floss_timer_stop(&_wii_reconnect_timer);
            _wii_link_lost_deadline_ms = 0;
            _bt_hal_shutdown();
        }
        break;

#if BT_HAL_ESP32
    case FLOSS_GAP_EVT_MODE_CHANGE:
        _bt_hal_wii_sniff_mode_changed(evt);
        break;
#endif

    case FLOSS_GAP_EVT_PAIRING_COMPLETE:
        // A Switch paired over Bluetooth: keep its key for USB pairing and the reconnect
        if (core_current_reportformat() == CORE_REPORTFORMAT_SWPRO)
        {
            const floss_bond_t *bond = floss_gap_bond_find(&evt->addr);
            if (bond)
            {
                ns_usbpair_s usbpair = {0};
                _bt_hal_addr_to_hoja(&evt->addr, usbpair.host_mac);
                // Big-endian, so the flash contents and debug logs stay readable
                _bt_hal_reverse_bytes(bond->key.key, usbpair.link_key, 16);
                ns_api_hook_set_usbpair(usbpair);
            }
        }
        break;

    default:
        break;
    }
}

/***********************************************/
/********* Stack lifecycle *********************/

// Everything that belongs to one mode; applied each time the stack starts
static void _bt_hal_mode_setup(core_params_s *params)
{
    _mode_wii = (params->core_report_format == CORE_REPORTFORMAT_WII);
    _mode_sinput = (params->core_report_format == CORE_REPORTFORMAT_SINPUT);
    _report_interval_us = _mode_wii      ? BT_HAL_WII_POLLING_RATE_MS * 1000u
                          : _mode_sinput ? BT_HAL_SINPUT_INTERVAL_US
                                         : BT_HAL_TARGET_POLLING_RATE_MS * 1000u;
    _pairing_mode = (params->core_boot_flags & COREBOOT_FLAG_PAIR) != 0;
    _bt_mode_ready = true;
}

static bool _bt_hal_mode_apply(void)
{
#if defined(HOJA_TRANSPORT_DONGLE_DRIVER)
    if (_mode_dongle)
        return _bt_hal_dongle_apply();
#endif
    floss_hid_config_defaults(&_hid_cfg);
    _hid_cfg.name = _bt_hal_hid->name;
    _hid_cfg.report_descriptor = _bt_hal_hid->hid_report_descriptor;
    _hid_cfg.report_descriptor_len = _bt_hal_hid->hid_report_descriptor_len;
    _hid_cfg.subclass = FLOSS_HID_SUBCLASS_GAMEPAD;
    _hid_cfg.class_of_device = _mode_wii ? NWII_HID_CLASS_OF_DEVICE : 0x002508;
    _hid_cfg.vendor_id_source = 2; // USB
    _hid_cfg.vendor_id = _bt_hal_hid->vid;
    _hid_cfg.product_id = _bt_hal_hid->pid;
    _hid_cfg.version = 0x0100;
    _hid_cfg.auto_discoverable = false;
    _hid_cfg.auto_reconnect = false;
    _hid_cfg.app_controls_scan = true;
    // The Wii only does legacy PIN pairing, and authenticates on its own terms; asking for
    // security ourselves breaks its temporary (no-pairing) connections
    _hid_cfg.no_security = _mode_wii;
    // SInput asks the host to poll every slot pair (1.25 ms, Windows' own rate). Asking for the
    // report interval lets the radio poll coarsely, and each report then waits for the next poll.
    _hid_cfg.qos_latency_us = _mode_sinput ? 1250u : 0;
#if defined(HOJA_BT_SINPUT_INFLIGHT)
    // Bench: how many SInput reports may wait in the radio (times its completion batching)
    if (_mode_sinput)
        _hid_cfg.max_inflight = HOJA_BT_SINPUT_INFLIGHT;
#endif

    if (_mode_wii)
    {
        // The Wii checks the HID record attributes, so serve a real remote's record verbatim. It
        // is registered first, so it gets the record handle it carries.
        const uint8_t *record = NULL;
        uint16_t record_len = 0;
        nwii_hid_get_sdp_record(&record, &record_len);
        _hid_cfg.sdp_record = record;
        _hid_cfg.sdp_record_len = record_len;
    }
    else
    {
        floss_sdp_hid_params_t p = {
            .service_name = _bt_hal_hid->name,
            .subclass = FLOSS_HID_SUBCLASS_GAMEPAD,
            .country_code = 33,
            .virtual_cable = true,
            .reconnect_initiate = true,
            .battery_power = false,
            .remote_wake = true,
            .normally_connectable = false,
            .boot_device = false,
            .supervision_timeout = 3200,
            .ssr_host_max_latency = 0xFFFF,
            .ssr_host_min_timeout = 0xFFFF,
            .report_descriptor = _bt_hal_hid->hid_report_descriptor,
            .report_descriptor_len = _bt_hal_hid->hid_report_descriptor_len,
        };
        _hid_cfg.sdp_record = _hid_record;
        _hid_cfg.sdp_record_len = floss_sdp_build_hid(_hid_record, sizeof(_hid_record), &p);
    }

    if (floss_hid_init(&_hid_cfg, &_bt_hal_hid_callbacks) != FLOSS_OK)
        return false;

    // Every mode lets the host take the master role. A Wii in particular hangs up on a remote that
    // refuses the role switch once other remotes are connected or a game is running. Sniff on a PC
    // (12.5 ms on Windows) caps SInput below its report rate.
    uint16_t policy = FLOSS_LINK_POLICY_ROLE_SWITCH;
    if (!_mode_sinput)
        policy |= FLOSS_LINK_POLICY_SNIFF;
    floss_gap_set_default_link_policy(policy);

    if (_mode_wii)
    {
        floss_l2cap_set_unknown_cid_hook(_bt_hal_wii_unknown_cid);
        floss_timer_start(&_wii_stall_timer, BT_HAL_WII_STALL_CHECK_MS * 1000u);
    }
    return true;
}

static void _bt_hal_timers_init(void)
{
    floss_timer_init(&_report_timer, _bt_hal_report_tick, NULL);
    floss_timer_init(&_clock_timer, _bt_hal_clock_tick, NULL);
    floss_timer_init(&_reconnect_timer, _bt_hal_reconnect_handler, NULL);
    floss_timer_init(&_wii_reconnect_timer, _bt_hal_wii_reconnect_handler, NULL);
    floss_timer_init(&_wii_page_stall_timer, _bt_hal_wii_page_stall_handler, NULL);
    floss_timer_init(&_wii_teardown_timer, _bt_hal_wii_teardown_handler, NULL);
    floss_timer_init(&_wii_stall_timer, _bt_hal_wii_stall_handler, NULL);
#if BT_HAL_ESP32
    floss_timer_init(&_wii_iac_timer, _bt_hal_wii_iac_handler, NULL);
    floss_timer_init(&_wii_sniff_timer, _bt_hal_wii_sniff_handler, NULL);
#endif
    floss_timer_init(&_call_timer, _bt_hal_call_timeout, NULL);
    floss_timer_init(&_swift_pair_timer, _bt_hal_swift_pair_timeout, NULL);
#if defined(HOJA_TRANSPORT_DONGLE_DRIVER)
    floss_timer_init(&_beacon_timer, _bt_hal_beacon_listened, NULL);
#endif
}

// (Re)start the stack with this address. A restart resets the controller, which drops every link
// at once: no callbacks run for them, so the session state is cleared here.
static bool _bt_hal_stack_start(const uint8_t *mac)
{
    BOOT_TIMELINE(TL_STACK, 0);
    _connected = false;
    _cfg_hold = false;
    _cfg_app_alone = false;
    _send_pending = false;
    _wii_acl_handle = BT_HAL_NO_HANDLE;
    _wii_teardown_handle = BT_HAL_NO_HANDLE;
    _wii_page_pending = false;
    _wii_stale_link = false;
#if BT_HAL_ESP32
    _wii_sniff = WII_SNIFF_IDLE;
    _wii_sniff_tries = 0;
#endif
    _call_handle = BT_HAL_NO_HANDLE;

#if BT_HAL_ESP32
    // The bridge starts its controller with the address, so a new one restarts the ESP32
    esp32_hci_set_radio_mac(mac);
    esp32_hci_packet_types_hold(_mode_wii);
    floss_init_t init = {
        .transport = esp32_hci_floss_transport(),
        .chipset = &esp32_hci_floss_chipset,
    };
#else
    floss_init_t init = {
        .transport = floss_cyw43_transport(),
        .chipset = &floss_chipset_cyw43,
    };
#endif
    if (floss_init(&init) != FLOSS_OK)
        return false;

    // floss_init forgets every timer
    _bt_hal_timers_init();
#if HOJA_BT_FLOSS_DIAG
    _diag_max_slots = 0;
    floss_snoop_set_hook(_bt_hal_diag_snoop);
#endif

    // The config app over BLE, registered first so its handles are the same in every mode: Windows
    // caches the GATT layout per address, and the address stays. The dongle link fills the air, so
    // its beacon is gentler.
    ble_config_setup(_bt_hal_hid ? _bt_hal_hid->name : NULL, _mode_dongle);
    floss_gap_security_t sec;
    floss_gap_security_defaults(&sec);
    sec.secure_connections = false; // Keys from USB pairing are P-192
    sec.pin_handler = _bt_hal_pin_handler;
    floss_gap_set_security(&sec);

    if (_bt_mode_ready && !_bt_hal_mode_apply())
        return false;

    // Listeners run in the order they were added. HID clears its session when the radio comes
    // up, so ours goes after it: a reconnect started on that event must not be cleared again.
    floss_gap_add_listener(_bt_hal_gap_event, NULL);

    floss_addr_t addr;
    _bt_hal_addr_from_hoja(mac, &addr);
    floss_hci_set_addr_override(&addr);
    memcpy(_radio_mac, mac, 6);

    _bt_hal_apply_scan();
    return floss_start() == FLOSS_OK;
}

// Restarts run from the task, never from inside the stack
static void _bt_hal_restart_as(const uint8_t *mac)
{
    memcpy(_restart_mac, mac, 6);
    _restart_pending = true;
    _connected = false;
    _send_pending = false;
}

// Brings the radio back with the current mode's address
static void _bt_hal_restart(void)
{
    _bt_hal_restart_as(core_current_params()->transport_dev_mac);
}

/***********************************************/
/********* Transport Defines *******************/

#if BT_HAL_ESP32
static bool _esp32_legacy = false; // The ESP32 is still on the old baseband
static bool _esp32_update = false; // The ESP32 is being updated (no stack)

// True when the ESP32 runs the HCI bridge. An old baseband answers the version request too.
static bool _bt_hal_esp32_bridge(void)
{
    uint16_t version = esp32_hci_firmware_version();
    return !version || version >= ESP32_HCI_BRIDGE_VERSION_MIN;
}
#endif

void transport_bt_stop()
{
    autodetect_pause(false);
#if BT_HAL_ESP32
    if (_esp32_legacy)
        esp32_legacy_bt_stop();
#endif
}

// Bring the radio up for this transport's mode, or back with it when already running (Auto mode
// moving on, or the dongle giving way to a host). Auto mode checks the saved hosts before any mode
// is set up.
static bool _bt_hal_stack_bringup(core_params_s *params)
{
    // A wired mode may have brought the radio up for the app alone (Auto's USB check does): this
    // transport runs it fully, so the restart below brings it back that way
    _config_only = false;
    _bt_hal_params = params;

    if (!_bt_hal_params || !_bt_hal_params->hid_device)
        return false;

    _bt_hal_hid = _bt_hal_params->hid_device;

    _bt_hal_mode_setup(params);

    if (!_bt_stack_up)
    {
        if (!_floss_lock)
            _floss_lock = spin_lock_init((uint)spin_lock_claim_unused(true));

#if BT_HAL_ESP32
        // The link to the bridge; the stack's transport open starts its controller
        if (!esp32_hci_backend_init(params))
            return false;
#else
        // Radio firmware, the shared bus and its background worker; never with radio firmware other
        // than the one this build was linked against
        if (!boot_radio_ready())
            return false;
        while (cyw43_arch_init())
        {
            sys_hal_sleep_ms(1000);
        }
#endif
        _bt_stack_up = true;
        return _bt_hal_stack_start(params->transport_dev_mac);
    }

    _bt_hal_restart();
    return true;
}

bool transport_bt_init(core_params_s *params)
{
    _mode_dongle = false;

#if BT_HAL_ESP32
    if (!params)
        return false;

    // ESP32 firmware update (no core or HID device)
    if (params->core_boot_flags & COREBOOT_FLAG_ALTFLASH)
    {
        _esp32_update = true;
        return esp32_hci_backend_init(params);
    }

    // Old baseband: its own driver until the ESP32 is updated
    if (!_bt_hal_esp32_bridge())
    {
        _esp32_legacy = true;
        bool ok = esp32_legacy_bt_init(params);
        esp32_hci_console_attach();
        return ok;
    }
#endif

    return _bt_hal_stack_bringup(params);
}

// The stack's share of the task loop, for both transports
static void _bt_hal_task(uint64_t timestamp)
{
    (void)timestamp;

#if BT_HAL_ESP32
    esp32_hci_backend_task(timestamp);
    // The ESP32 lost its links behind the stack's back: restart the stack, which opens the
    // transport with a fresh ESP32
    if (esp32_hci_take_radio_fault())
        _bt_hal_restart();
#endif

#if HOJA_BT_FLOSS_DIAG
    uint32_t task_now = time_us_32();
    if (_diag_task_last_us && (task_now - _diag_task_last_us) > _diag_task_gap_max_us)
        _diag_task_gap_max_us = task_now - _diag_task_last_us;
    _diag_task_last_us = task_now;
    _diag_nested_us = 0;
    _diag_nested_txn = 0;
    uint32_t poll_txn0 = _diag_bus_count;
#endif

#if defined(HOJA_TRANSPORT_DONGLE_DRIVER)
    if (_mode_dongle)
        _bt_hal_dongle_prebuild();
#endif

    floss_poll();

#if defined(HOJA_NS2_BLE_PROBE) && HOJA_NS2_BLE_PROBE
    ns2_bt_probe_ble_task();
#endif

#if defined(HOJA_TRANSPORT_DONGLE_DRIVER)
    // The next report's send is a deadline for the task loop (see tasks_set_deadline)
    uint32_t due;
    if (_mode_dongle && floss_link_next_report_at(&due))
        tasks_set_deadline(sys_hal_now_us() + (uint64_t)(int64_t)(int32_t)(due - time_us_32()));
    else
        tasks_set_deadline(0);
#endif

#if HOJA_BT_FLOSS_DIAG
    uint32_t poll_us = (time_us_32() - task_now) - _diag_nested_us;
    if (poll_us > _diag_poll_max_us)
        _diag_poll_max_us = poll_us;
    uint32_t poll_txn = (_diag_bus_count - poll_txn0) - _diag_nested_txn;
    if (poll_txn > _diag_poll_txn_max)
        _diag_poll_txn_max = (uint8_t)(poll_txn > 255u ? 255u : poll_txn);
#endif

    // A shutdown asked for from a Bluetooth callback or by the app leaving runs here, outside the
    // stack, in every mode
    if (_shutdown_pending)
    {
#if defined(HOJA_NS2_PROBE_LOG)
        ns2_bt_probe_flush();
#endif
        _shutdown_pending = false;
        transport_evt_cb((tp_evt_s){
            .evt = TP_EVT_POWERCOMMAND,
            .evt_powercommand = {.power_command = TP_POWERCOMMAND_SHUTDOWN},
        });
        return;
    }

    if (_restart_pending)
    {
        _restart_pending = false;
        _bt_hal_stack_start(_restart_mac);
        return;
    }
    if (_wii_stale_link)
    {
        _wii_stale_link = false;
        if (_bt_hal_is_wii())
            _bt_hal_wii_radio_cycle();
        return;
    }

    ble_config_task(timestamp);
    _bt_hal_ble_config_poll();
    _bt_hal_config_app_poll();

#if defined(HOJA_TRANSPORT_DONGLE_DRIVER)
    if (_mode_dongle)
    {
        _bt_hal_dongle_task(timestamp);
        return;
    }
#endif

    // The host closed the HID channels; FLOSS closes the link after it
    if (_connected && floss_hid_state() != FLOSS_HID_STATE_CONNECTED)
        _bt_hal_session_closed();

    _bt_hal_try_send();

    bt_hal_inbound_report_s inbound;
    if (hoja_fifo_bt_inbound_pop(&_bt_inbound_fifo, &inbound))
    {
        core_report_tunnel_cb(inbound.data, inbound.len);
    }
}

// Wired modes: Plus + Minus brings the radio up for BLE config alone (LE only, invisible to
// Classic) and opens the beacon. The first start takes the radio's bring-up (~1 s on the RM2).
// mac_mode: the mode whose address the radio starts with
static bool _bt_hal_config_only_start(core_reportformat_t mac_mode)
{
    core_params_s *params = core_current_params();
    if (!params)
        return false;

#if BT_HAL_ESP32
    // The old baseband has no HCI
    if (!_bt_hal_esp32_bridge())
        return false;
#endif

    _config_only = true;
    _mode_dongle = false;
    _bt_mode_ready = false;
    _pairing_mode = false;
    _bt_hal_params = params;
    _bt_hal_hid = params->hid_device;

    if (!_floss_lock)
        _floss_lock = spin_lock_init((uint)spin_lock_claim_unused(true));

#if BT_HAL_ESP32
    if (!esp32_hci_backend_init(params))
        return false;
#else
    if (!boot_radio_ready())
        return false;
    while (cyw43_arch_init())
    {
        sys_hal_sleep_ms(1000);
    }
#endif
    _bt_stack_up = true;

    // A valid address for the controller; LE runs from its own random one
    uint8_t mac[6];
    transport_mode_mac(mac, mac_mode);
    return _bt_hal_stack_start(mac);
}

bool transport_bt_radio_up(void)
{
    return _bt_stack_up;
}

void transport_bt_radio_warm(void)
{
    // Under the address Auto calls with first: the first saved host's mode (Switch, Wii, then
    // SInput). The ESP32 only takes a new address by restarting (1.6 s).
    core_reportformat_t next = CORE_REPORTFORMAT_SWPRO;
    if (!transport_bt_host_paired(CORE_REPORTFORMAT_SWPRO))
    {
        if (transport_bt_host_paired(CORE_REPORTFORMAT_WII))
            next = CORE_REPORTFORMAT_WII;
        else if (transport_bt_host_paired(CORE_REPORTFORMAT_SINPUT))
            next = CORE_REPORTFORMAT_SINPUT;
    }
    if (!_bt_stack_up)
        _bt_hal_config_only_start(next);
}

void transport_bt_radio_off(void)
{
    // Only a radio started for LE alone: a wireless mode owns its own
    if (!_bt_stack_up || !_config_only)
        return;
#if BT_HAL_ESP32
    esp32_hci_backend_stop();
#else
    cyw43_arch_deinit();
#endif
    _bt_stack_up = false;
    _config_only = false;
}

bool transport_bt_forget_supported(void)
{
    return true;
}

bool transport_bt_forget_host(core_reportformat_t format)
{
    uint8_t *mac = NULL;
    switch (format)
    {
    case CORE_REPORTFORMAT_SWPRO:
        mac = gamepad_config->host_mac_switch;
        break;

    case CORE_REPORTFORMAT_WII:
        mac = gamepad_config->host_mac_wii;
        break;

    case CORE_REPORTFORMAT_SINPUT:
        mac = gamepad_config->host_mac_sinput;
        break;

    default:
        return false;
    }

    // Its keys from every address we paired it under, whether or not the radio runs now
    if (_bt_hal_is_stored_identity_valid(mac))
    {
        floss_addr_t addr;
        _bt_hal_addr_from_hoja(mac, &addr);
        floss_gap_bond_forget(&addr);
    }
    memset(mac, 0, 6);
    // The Switch pairs over USB and hands us its key
    if (format == CORE_REPORTFORMAT_SWPRO)
        memset(switchpair_config->link_key, 0, sizeof(switchpair_config->link_key));
    settings_commit_blocks();
    return true;
}

bool transport_bt_host_paired(core_reportformat_t format)
{
    switch (format)
    {
    case CORE_REPORTFORMAT_SWPRO:
        // The Switch pairs over USB: its address and the key it gave us
        return _bt_hal_is_stored_identity_valid(gamepad_config->host_mac_switch) &&
               _bt_hal_is_stored_identity_valid(switchpair_config->link_key);

    case CORE_REPORTFORMAT_WII:
        return _bt_hal_is_stored_identity_valid(gamepad_config->host_mac_wii);

    case CORE_REPORTFORMAT_SINPUT:
        return _bt_hal_is_stored_identity_valid(gamepad_config->host_mac_sinput);

    default:
        return false;
    }
}

void transport_bt_config_task(uint64_t timestamp)
{
    if (!_config_only)
    {
        mapper_input_s in = {0};
        hover_access_safe(&in);
        bool chord = in.presses[INPUT_CODE_START] && in.presses[INPUT_CODE_SELECT];
        bool pressed = chord && !_config_chord;
        _config_chord = chord;
        // The press, or the restart after an update the app sent (it reconnects)
        if ((pressed || boot_update_take_beacon()) && _bt_hal_config_only_start(CORE_REPORTFORMAT_SINPUT))
            ble_config_open_beacon();
        return;
    }
    _bt_hal_task(timestamp);
}

void transport_bt_task(uint64_t timestamp)
{
#if BT_HAL_ESP32
    if (_esp32_legacy)
    {
        esp32_legacy_bt_task(timestamp);
        return;
    }
    if (_esp32_update)
    {
        esp32_hci_backend_task(timestamp);
        return;
    }
#endif
    _bt_hal_task(timestamp);
}

/***********************************************/
/********* Dongle (transport_dongle_*) ***********/

#if defined(HOJA_TRANSPORT_DONGLE_DRIVER)
void transport_dongle_stop(void)
{
    // The radio stays up for whatever comes next (Auto mode moving on to a host restarts it)
    webusb_set_sink(NULL);
    if (_dongle_rel)
    {
        _dongle_rel = NULL;
        dongle_api_gamepad_link_set_up(false);
    }
    _bt_hal_dongle_notify_connection(false);
    _dongle_running = false;
    _mode_dongle = false;
    _dongle_mode_request = CORE_REPORTFORMAT_UNDEFINED;
}

bool transport_dongle_init(core_params_s *params)
{
    _bt_hal_dongle_fill_cfg(params);

    // Already up: the mode changed to follow the dongle, so only our identity changes
    if (_dongle_running)
    {
        _bt_hal_params = params;
        _bt_hal_hid = params->hid_device;
        dongle_api_gamepad_set_identity(_dongle_cfg.mode, _dongle_cfg.vid, _dongle_cfg.pid, _dongle_cfg.name,
                                        _dongle_cfg.manufacturer);
        return true;
    }

#if BT_HAL_ESP32
    // The old baseband has no HCI for the link
    if (!_bt_hal_esp32_bridge())
        return false;
#endif

    dongle_api_gamepad_link_init(&_dongle_cfg);
    _dongle_rel = NULL;
    _dongle_mode_request = CORE_REPORTFORMAT_UNDEFINED;
    _dongle_config_rx_head = 0;
    _dongle_config_rx_tail = 0;
    _mode_dongle = true;
    if (!_bt_hal_stack_bringup(params))
    {
        _mode_dongle = false;
        return false;
    }
    webusb_set_sink(&_bt_hal_dongle_webusb_sink);
    _dongle_running = true;
    return true;
}

void transport_dongle_task(uint64_t timestamp)
{
    if (_dongle_running)
        _bt_hal_task(timestamp);
}

bool transport_dongle_take_mode(core_reportformat_t *format)
{
    if (!_dongle_running || _dongle_mode_request == CORE_REPORTFORMAT_UNDEFINED)
        return false;
    *format = _dongle_mode_request;
    _dongle_mode_request = CORE_REPORTFORMAT_UNDEFINED;
    return true;
}

bool transport_dongle_choosing(void)
{
    return _dongle_running && !_dongle_cfg.mode_forced && !dongle_api_gamepad_adopted();
}

void transport_dongle_saved(uint8_t mac[6])
{
    floss_addr_t addr;
    if (floss_link_stored_peer(FLOSS_LINK_CLASSIC, &addr))
        _bt_hal_addr_to_hoja(&addr, mac);
    else
        memset(mac, 0, 6);
}

// The next dongle comes from a pairing again; until then any free one is used for the session
bool transport_dongle_forget(void)
{
    floss_link_forget_stored(FLOSS_LINK_CLASSIC);
    return true;
}

uint8_t transport_dongle_static_supported(void)
{
    return 1;
}

uint8_t transport_dongle_static_part_status(void)
{
    return transport_bt_static_part_status();
}
#endif

/***********************************************/
/********* Static info *************************/

// The ESP32 driver provides its own (esp32_hci.c)
#if !BT_HAL_ESP32
// Once per boot (the Bluetooth and dongle checks both ask): each probe loads the radio firmware
static uint32_t _bt_hal_probe_wireless(void)
{
    static int8_t found = -1;
    if (found < 0)
    {
        found = (boot_radio_ready() && !cyw43_arch_init()) ? 1 : 0;
        if (found)
            cyw43_arch_deinit();
    }
    return (uint32_t)found;
}

void transport_bt_static_get_caps(transport_bt_static_caps_s *caps)
{
    if (caps == NULL)
    {
        return;
    }

    caps->bdr_supported = 1;
    caps->ble_supported = 0;
    caps->external_update_supported = 0;
}

uint8_t transport_bt_static_part_status(void)
{
    return _bt_hal_probe_wireless() > 0u ? TRANSPORT_WIRELESS_PART_OK : TRANSPORT_WIRELESS_PART_ERROR;
}

uint16_t transport_bt_static_external_version(void)
{
    return 0;
}

const char *bluetooth_driver_part_code(void)
{
    return "RPI RM2";
}
#endif

#endif
