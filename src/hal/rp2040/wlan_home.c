/*
 * WLAN on the home network, for HHL Gamepad WLAN on a PC: the gamepad's choice when no HOJA dongle is
 * around and a home network is set in the config app.
 *
 * The gamepad broadcasts a beacon every second: who it is, its mode, and which PC has it open. A PC
 * opens it with OPEN (the send period it wants, its session and name), which also takes it over
 * from another PC, and repeats OPEN to keep it; CLOS or 3 s of silence frees it. The owner gets one
 * packet per period, stamped with the gamepad's clock, and echoes each back: the echo gives the
 * round trip and confirms command replies, which are resent in place of input until it arrives.
 *
 * The owner sends the host's output reports (OUT1) and the config app's commands (CFG1) in one
 * acknowledged queue. Config replies (CFR1) are resent until echoed; the app's live input view
 * (CFI1) just goes, newest wins.
 *
 * The owner can also set the mode (MOD1): SInput, XInput or Slippi, the ones it opens. The gamepad
 * changes mode without dropping the link, and nothing is saved; the PC repeats MOD1 while the
 * mode differs, so it also wins after the gamepad restarts.
 */

#include "board_config.h"

#if defined(HOJA_TRANSPORT_WLAN_DRIVER) && (HOJA_TRANSPORT_WLAN_DRIVER == WLAN_DRIVER_HAL)

#include <string.h>

#include "hal/rp2040/wlan_home.h"

#include "cores/cores.h"
#include "transport/transport.h"
#include "usb/webusb.h"
#include "utilities/settings.h"
#include "hal/sys_hal.h"

#include "pico/cyw43_arch.h"
#include "pico/time.h"
#include "lwip/pbuf.h"
#include "lwip/udp.h"

#define HOME_PORT           51700
#define HOME_PC_PORT        51701 // Where PCs listen for beacons
#define HOME_MAGIC_OPEN     0x4E45504Fu // "OPEN"
#define HOME_MAGIC_CLOSE    0x534F4C43u // "CLOS"
#define HOME_MAGIC_BEACON   0x424A4F48u // "HOJB"
#define HOME_MAGIC_DATA     0x3154414Cu // "LAT1"
#define HOME_MAGIC_OUT      0x3154554Fu // "OUT1": an output report from the host
#define HOME_MAGIC_CONFIG   0x31474643u // "CFG1": a config app command
#define HOME_MAGIC_REPLY    0x31524643u // "CFR1": a config reply to the app
#define HOME_MAGIC_LIVE     0x31494643u // "CFI1": the app's live input view
#define HOME_MAGIC_MODE     0x31444F4Du // "MOD1": the mode the owner wants

#define HOME_BEACON_US      (1000u * 1000u)
#define HOME_PC_LOST_US     (3u * 1000u * 1000u)
#define HOME_REJOIN_US      (5u * 1000u * 1000u)
#define HOME_GIVE_UP_US     (30u * 1000u * 1000u) // Then back to looking for a dongle
#define HOME_IDLE_OFF_US    (30u * 1000u * 1000u) // A PC had it and went away: power off
#define HOME_REPLY_RESEND_US 8000u
#define HOME_REPLY_WAIT_US  200000u
#define HOME_IN_SLOTS       8
#define HOME_REPLY_SLOTS    16

#define HOME_PC_NAME_LEN    16
#define HOME_PAD_NAME_LEN   32
#define HOME_USER_NAME_LEN  24

typedef struct __attribute__((packed))
{
    uint32_t magic;     // HOME_MAGIC_OPEN
    uint32_t period_us; // How often the gamepad should send
    uint32_t session;   // Random per app run, never 0
    char     name[HOME_PC_NAME_LEN]; // The PC's name, for the other PCs' lists
} home_open_s;

typedef struct __attribute__((packed))
{
    uint32_t magic;   // HOME_MAGIC_CLOSE
    uint32_t session; // Only the owner's session frees it
} home_close_s;

typedef struct __attribute__((packed))
{
    uint32_t magic;         // HOME_MAGIC_MODE
    uint32_t session;       // The owner's
    uint8_t  report_format; // core_reportformat_t
    uint8_t  reserved[3];
} home_mode_s;

typedef struct __attribute__((packed))
{
    uint32_t magic;          // HOME_MAGIC_BEACON
    uint8_t  mac[6];         // Stable ID
    uint16_t vid;
    uint16_t pid;
    uint8_t  report_format;  // core_reportformat_t
    int8_t   rssi;
    uint32_t owner_session;  // 0 = free
    char     owner_name[HOME_PC_NAME_LEN];
    char     name[HOME_PAD_NAME_LEN];
    char     user_name[HOME_USER_NAME_LEN]; // Set in the config app; empty if not
} home_beacon_s;

typedef struct __attribute__((packed))
{
    uint32_t magic;       // HOME_MAGIC_DATA
    uint32_t seq;
    uint64_t sent_us;     // Gamepad clock when sampled
    uint32_t rtt_us;      // Latest round trip, from the PC's echo of an earlier packet
    uint32_t rtt_seq;
    int32_t  rssi;
    uint8_t  report_size;
    uint8_t  report[64];  // The current input report, report ID first
    uint16_t rel_token;   // Non-zero on a command reply: resent until echoed
    uint16_t in_ack;      // Token of the last OUT1/CFG1 handled
    uint32_t reserved[7]; // Was link diagnostics; kept so the layout stays put
    uint8_t  report_format;
} home_data_s;

// OUT1, CFG1, CFR1 and CFI1 share one layout
typedef struct __attribute__((packed))
{
    uint32_t magic;
    uint16_t token;    // Non-zero, new for each one (CFI1: unused)
    uint16_t len;
    uint8_t  data[64]; // Report ID first, as over USB
} home_msg_s;

static struct udp_pcb *_pcb = NULL;
static core_params_s *_params = NULL;
static bool _running = false;

static uint64_t _down_since_us = 0; // Since the link was last up (or since we started joining)
static uint64_t _last_join_us = 0;
static bool _link_up = false;

// The PC that has the gamepad open (written in the lwIP callback)
static volatile bool _pc_known = false;
static ip_addr_t _pc_addr;
static volatile uint16_t _pc_port = 0;
static volatile uint32_t _period_us = 4000;
static volatile uint64_t _pc_seen_us = 0;

// The mode the owner asked for, until the WLAN transport takes it
static volatile core_reportformat_t _mode_request = CORE_REPORTFORMAT_UNDEFINED;
static volatile uint32_t _owner_session = 0;
static volatile bool _ever_opened = false;
static bool _had_owner = false;
static uint64_t _owner_gone_us = 0;
static char _owner_name[HOME_PC_NAME_LEN];
static uint64_t _next_beacon_us = 0;

static volatile uint32_t _rtt_us = 0;
static volatile uint32_t _rtt_seq = 0;
static uint32_t _seq = 0;
static bool _streaming = false;
static uint64_t _next_send_us = 0;
static int32_t _rssi = 0;

// A command reply to the host, resent in place of input until echoed
static bool _rel_pending = false;
static uint16_t _rel_token = 0;
static uint8_t _rel_size = 0;
static uint8_t _rel_report[64];
static volatile uint16_t _rel_echoed = 0;

// Output reports and config commands from the PC, queued in the callback, handled in the task
static home_msg_s _in_ring[HOME_IN_SLOTS];
static volatile uint8_t _in_head = 0, _in_tail = 0;
static volatile uint16_t _in_last_queued = 0;
static uint16_t _in_ack = 0;

// Config replies to the PC, oldest first, each resent until echoed
static home_msg_s _reply_ring[HOME_REPLY_SLOTS];
static volatile uint8_t _reply_head = 0, _reply_tail = 0;
static uint16_t _reply_token = 0;
static volatile uint16_t _reply_echoed = 0;
static uint64_t _reply_sent_us = 0;

static void _set_connected(bool connected)
{
    tp_evt_s evt = {
        .evt = TP_EVT_CONNECTIONCHANGE,
        .evt_connectionchange = {.connection = connected ? TP_CONNECTION_CONNECTED : TP_CONNECTION_DISCONNECTED},
    };
    transport_evt_cb(evt);
}

// ---- Receive (lwIP callback) ----

static void _udp_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port)
{
    (void)arg;
    (void)pcb;
    if (p == NULL)
        return;

    uint32_t magic = 0;
    if (p->tot_len >= sizeof(magic))
        pbuf_copy_partial(p, &magic, sizeof(magic), 0);

    if (magic == HOME_MAGIC_OPEN && p->tot_len == sizeof(home_open_s))
    {
        // Opening, keeping, or taking it from another PC: the latest OPEN wins
        home_open_s open;
        pbuf_copy_partial(p, &open, sizeof(open), 0);
        if (open.session != 0)
        {
            ip_addr_copy(_pc_addr, *addr);
            _pc_port = port;
            if (open.period_us >= 500 && open.period_us <= 100000)
                _period_us = open.period_us;
            if (open.session != _owner_session)
            {
                memcpy(_owner_name, open.name, sizeof(_owner_name));
                _owner_name[sizeof(_owner_name) - 1] = '\0';
                _owner_session = open.session;
                _next_beacon_us = 0; // Everyone sees the new owner at once
            }
            _pc_seen_us = time_us_64();
            _pc_known = true;
            _ever_opened = true;
        }
    }
    else if (magic == HOME_MAGIC_MODE && p->tot_len == sizeof(home_mode_s))
    {
        // Only the owner sets the mode, and only to one it can open
        home_mode_s mode;
        pbuf_copy_partial(p, &mode, sizeof(mode), 0);
        core_reportformat_t format = (core_reportformat_t)mode.report_format;
        bool supported = (format == CORE_REPORTFORMAT_SINPUT) || (format == CORE_REPORTFORMAT_XINPUT) ||
                         (format == CORE_REPORTFORMAT_SLIPPI);
        if ((mode.session != 0) && (mode.session == _owner_session) && supported &&
            (format != core_current_reportformat()))
            _mode_request = format;
    }
    else if (magic == HOME_MAGIC_CLOSE && p->tot_len == sizeof(home_close_s))
    {
        home_close_s close;
        pbuf_copy_partial(p, &close, sizeof(close), 0);
        if (close.session != 0 && close.session == _owner_session)
        {
            _owner_session = 0;
            _pc_known = false;
            _next_beacon_us = 0;
        }
    }
    else if (magic == HOME_MAGIC_DATA && p->tot_len == sizeof(home_data_s))
    {
        // The owner's echo of one of our packets
        home_data_s echo;
        pbuf_copy_partial(p, &echo, sizeof(echo), 0);
        const uint64_t now = time_us_64();
        _rtt_us = (uint32_t)(now - echo.sent_us);
        _rtt_seq = echo.seq;
        if (echo.rel_token != 0)
            _rel_echoed = echo.rel_token;
        _pc_seen_us = now;
    }
    else if ((magic == HOME_MAGIC_OUT || magic == HOME_MAGIC_CONFIG) && p->tot_len == sizeof(home_msg_s))
    {
        // The PC resends until we ack, so queue each token once
        home_msg_s msg;
        pbuf_copy_partial(p, &msg, sizeof(msg), 0);
        const uint8_t next = (uint8_t)((_in_head + 1u) % HOME_IN_SLOTS);
        if (msg.token != 0 && msg.token != _in_last_queued && msg.len <= sizeof(msg.data) && next != _in_tail)
        {
            _in_ring[_in_head] = msg;
            _in_head = next;
            _in_last_queued = msg.token;
        }
    }
    else if (magic == HOME_MAGIC_REPLY && p->tot_len == sizeof(home_msg_s))
    {
        // The PC's echo of a config reply: that one arrived
        home_msg_s echo;
        pbuf_copy_partial(p, &echo, sizeof(echo), 0);
        _reply_echoed = echo.token;
    }

    pbuf_free(p);
}

// ---- Send ----

static void _udp_send(const void *data, uint16_t size, const ip_addr_t *to, uint16_t port)
{
    cyw43_arch_lwip_begin();
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, size, PBUF_RAM);
    if (p != NULL)
    {
        memcpy(p->payload, data, size);
        udp_sendto(_pcb, p, to, port);
        pbuf_free(p);
    }
    cyw43_arch_lwip_end();
}

static void _send_data(void)
{
    home_data_s pkt = {
        .magic = HOME_MAGIC_DATA,
        .seq = _seq++,
        .rtt_us = _rtt_us,
        .rtt_seq = _rtt_seq,
        .rssi = _rssi,
        .in_ack = _in_ack,
        .report_format = (uint8_t)core_current_reportformat(),
    };

    // A command reply is resent, in place of input, until the PC has echoed it
    if (_rel_pending && _rel_echoed == _rel_token)
        _rel_pending = false;

    if (!_rel_pending)
    {
        core_report_s report = {0};
        if (core_get_generated_report(&report))
        {
            pkt.report_size = report.size;
            memcpy(pkt.report, report.data, sizeof(pkt.report));

            if (report.reliable)
            {
                _rel_token = (uint16_t)(_rel_token + 1u);
                if (_rel_token == 0)
                    _rel_token = 1;
                _rel_size = report.size;
                memcpy(_rel_report, report.data, sizeof(_rel_report));
                _rel_pending = true;
            }
        }
    }

    if (_rel_pending)
    {
        pkt.report_size = _rel_size;
        memcpy(pkt.report, _rel_report, sizeof(pkt.report));
        pkt.rel_token = _rel_token;
    }

    pkt.sent_us = time_us_64();
    _udp_send(&pkt, sizeof(pkt), &_pc_addr, _pc_port);
}

// Tell every PC on the network who we are, our mode, and who has us open
static void _send_beacon(void)
{
    home_beacon_s beacon = {
        .magic = HOME_MAGIC_BEACON,
        .report_format = (uint8_t)core_current_reportformat(),
        .rssi = (int8_t)_rssi,
        .owner_session = _pc_known ? _owner_session : 0,
    };

    if (_params && _params->hid_device)
    {
        beacon.vid = _params->hid_device->vid;
        beacon.pid = _params->hid_device->pid;
        strncpy(beacon.name, _params->hid_device->name, sizeof(beacon.name) - 1);
    }
    if (beacon.owner_session != 0)
        memcpy(beacon.owner_name, _owner_name, sizeof(beacon.owner_name));

    // Unset settings read as 0x00 or 0xFF
    if (user_config && user_config->user_name[0] != 0x00 && user_config->user_name[0] != 0xFF)
        memcpy(beacon.user_name, user_config->user_name, sizeof(beacon.user_name));

    ip_addr_t everyone;
    IP4_ADDR(ip_2_ip4(&everyone), 255, 255, 255, 255);
    IP_SET_TYPE(&everyone, IPADDR_TYPE_V4);

    cyw43_arch_lwip_begin();
    cyw43_wifi_get_mac(&cyw43_state, CYW43_ITF_STA, beacon.mac);
    cyw43_arch_lwip_end();
    _udp_send(&beacon, sizeof(beacon), &everyone, HOME_PC_PORT);
}

// The oldest unconfirmed config reply goes (again) every few milliseconds
static void _send_replies(uint64_t now_us)
{
    if (_reply_tail != _reply_head && _reply_echoed == _reply_ring[_reply_tail].token)
    {
        _reply_tail = (uint8_t)((_reply_tail + 1u) % HOME_REPLY_SLOTS);
        _reply_sent_us = 0;
    }

    if (_reply_tail != _reply_head && _pc_known && (now_us - _reply_sent_us) >= HOME_REPLY_RESEND_US)
    {
        _udp_send(&_reply_ring[_reply_tail], sizeof(home_msg_s), &_pc_addr, _pc_port);
        _reply_sent_us = now_us;
    }
}

// ---- The config app's WebUSB, through the PC ----

static bool _sink_send(const uint8_t *data, uint16_t size)
{
    // A big block can fill the queue: keep sending while the PC's echoes free it
    uint64_t until = time_us_64() + HOME_REPLY_WAIT_US;
    uint8_t next;
    while ((next = (uint8_t)((_reply_head + 1u) % HOME_REPLY_SLOTS)) == _reply_tail)
    {
        if (time_us_64() > until || !_pc_known)
            return false;
        _send_replies(time_us_64());
        sys_hal_sleep_ms(1);
    }

    home_msg_s *msg = &_reply_ring[_reply_head];
    memset(msg, 0, sizeof(*msg));
    msg->magic = HOME_MAGIC_REPLY;
    _reply_token = (uint16_t)(_reply_token == 0xFFFF ? 1 : _reply_token + 1u);
    msg->token = _reply_token;
    msg->len = size > sizeof(msg->data) ? sizeof(msg->data) : size;
    memcpy(msg->data, data, msg->len);
    _reply_head = next;
    return true;
}

static bool _sink_send_input(const uint8_t *data, uint16_t size)
{
    if (!_pc_known)
        return false;
    home_msg_s msg = {.magic = HOME_MAGIC_LIVE, .len = size > 64 ? 64 : size};
    memcpy(msg.data, data, msg.len);
    _udp_send(&msg, sizeof(msg), &_pc_addr, _pc_port);
    return true;
}

static bool _sink_ready(int timeout_ms)
{
    (void)timeout_ms;
    return _pc_known;
}

static const webusb_sink_s _home_sink = {
    .send       = _sink_send,
    .send_input = _sink_send_input,
    .ready      = _sink_ready,
};

// ---- Joining ----

static void _join(uint64_t now_us)
{
    _last_join_us = now_us;
    const bool open = wlan_config->password[0] == '\0';
    cyw43_arch_lwip_begin();
    cyw43_arch_wifi_connect_async(wlan_config->ssid, open ? NULL : wlan_config->password,
                                  open ? CYW43_AUTH_OPEN : CYW43_AUTH_WPA2_AES_PSK);
    cyw43_arch_lwip_end();
}

bool wlan_home_configured(void)
{
    return wlan_config && (wlan_config->flags & WLAN_FLAG_HOME_ENABLED) && wlan_config->ssid[0] != '\0';
}

bool wlan_home_is_ssid(const char *ssid, uint8_t len)
{
    return wlan_home_configured() && len == strlen(wlan_config->ssid) && memcmp(ssid, wlan_config->ssid, len) == 0;
}

// The mode changed: beacon the new identity now, so the PC builds its device for the new mode
void wlan_home_set_params(core_params_s *params)
{
    _params = params;
    _next_beacon_us = 0;
}

bool wlan_home_take_mode(core_reportformat_t *format)
{
    if (_mode_request == CORE_REPORTFORMAT_UNDEFINED)
        return false;
    *format = _mode_request;
    _mode_request = CORE_REPORTFORMAT_UNDEFINED;
    return true;
}

bool wlan_home_was_opened(void)
{
    return _ever_opened;
}

// Opened by a PC since power-up, and with none for a while now: time to power off
bool wlan_home_idle(uint64_t now_us)
{
    return _ever_opened && !_had_owner && (now_us - _owner_gone_us) >= HOME_IDLE_OFF_US;
}

bool wlan_home_start(core_params_s *params)
{
    _params = params;
    if (_running)
        return true;

    // The radio is already up for the dongle search; same settings as the dongle link: no
    // roaming, no interference scans that take it off channel, no power saving
    cyw43_arch_enable_sta_mode();
    cyw43_wifi_set_roam_enabled(&cyw43_state, false);
    cyw43_wifi_set_interference_mode(&cyw43_state, CYW43_IFMODE_NONE);
    cyw43_wifi_pm(&cyw43_state, CYW43_NONE_PM);

    cyw43_arch_lwip_begin();
    _pcb = udp_new();
    if (_pcb != NULL)
    {
        udp_bind(_pcb, IP_ANY_TYPE, HOME_PORT);
        ip_set_option(_pcb, SOF_BROADCAST);
        udp_recv(_pcb, _udp_recv, NULL);
    }
    cyw43_arch_lwip_end();
    if (_pcb == NULL)
        return false;

    _link_up = false;
    _pc_known = false;
    _owner_session = 0;
    _streaming = false;
    _in_head = _in_tail = 0;
    _reply_head = _reply_tail = 0;
    _next_beacon_us = 0;
    _down_since_us = time_us_64();
    _join(_down_since_us);
    webusb_set_sink(&_home_sink);
    _running = true;
    return true;
}

void wlan_home_stop(void)
{
    if (!_running)
        return;

    if (_streaming)
        _set_connected(false);
    webusb_set_sink(NULL);
    cyw43_arch_lwip_begin();
    udp_remove(_pcb);
    cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
    cyw43_arch_lwip_end();
    _pcb = NULL;
    _running = false;
    _streaming = false;
    _pc_known = false;
}

bool wlan_home_task(uint64_t now_us)
{
    if (!_running)
        return false;

    const int status = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
    const bool link_up = status == CYW43_LINK_UP;
    if (!link_up && _link_up)
        _down_since_us = now_us;
    if (link_up && !_link_up)
    {
        // The radio must not sleep through packets
        cyw43_arch_lwip_begin();
        cyw43_wifi_pm(&cyw43_state, CYW43_NONE_PM);
        cyw43_arch_lwip_end();
    }
    _link_up = link_up;

    // Join again only after a real failure that lasts, never while joining or waiting for an
    // address (a router's DHCP can take several seconds). Down for long: give up, so the caller
    // looks for a dongle again.
    if (!link_up)
    {
        if ((now_us - _down_since_us) >= HOME_GIVE_UP_US)
            return false;
        const bool failed = (status == CYW43_LINK_DOWN) || (status < 0);
        if (failed && (now_us - _last_join_us) >= HOME_REJOIN_US)
            _join(now_us);
        return true;
    }

    if (now_us >= _next_beacon_us)
    {
        _send_beacon();
        _next_beacon_us = now_us + HOME_BEACON_US;
    }

    // Forget a PC that went quiet. An echo can arrive after now_us was taken, so only a time
    // before it counts.
    const uint64_t pc_seen_us = _pc_seen_us;
    if (_pc_known && (pc_seen_us < now_us) && (now_us - pc_seen_us) >= HOME_PC_LOST_US)
    {
        _pc_known = false;
        _owner_session = 0;
        _next_beacon_us = 0;
        if (_streaming)
            _set_connected(false);
        _streaming = false;
    }

    // When its PC left: the idle power-off counts from there
    if (_had_owner && !_pc_known)
        _owner_gone_us = now_us;
    _had_owner = _pc_known;

    if (!_pc_known)
        return true;

    // Output reports go to the core and config commands to the WebUSB handler, as over USB
    while (_in_tail != _in_head)
    {
        home_msg_s *msg = &_in_ring[_in_tail];
        if (msg->magic == HOME_MAGIC_CONFIG)
            webusb_command_handler(msg->data, msg->len);
        else
            core_report_tunnel_cb(msg->data, msg->len);
        _in_ack = msg->token;
        _in_tail = (uint8_t)((_in_tail + 1u) % HOME_IN_SLOTS);
    }
    webusb_send_rawinput(now_us);
    _send_replies(now_us);

    if (!_streaming)
    {
        _streaming = true;
        _next_send_us = now_us;
        _set_connected(true);
    }

    if (now_us >= _next_send_us)
    {
        if ((_seq % 256u) == 0u)
        {
            cyw43_arch_lwip_begin();
            cyw43_wifi_get_rssi(&cyw43_state, &_rssi);
            cyw43_arch_lwip_end();
        }

        _send_data();
        _next_send_us += _period_us;

        // Fell far behind (a stall): carry on from now rather than send a burst
        if (now_us > _next_send_us + 100000u)
            _next_send_us = now_us;
    }
    return true;
}

#endif
