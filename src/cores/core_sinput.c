#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "cores/cores.h"
#include "transport/transport.h"

#include "hoja.h"
#include "board_config.h"

#include "utilities/static_config.h"
#include "utilities/settings.h"

#include "input/mapper.h"
#include "input/hover.h"
#include "input/dpad.h"
#include "input/imu.h"

#include "devices/battery.h"
#include "devices/fuelgauge.h"
#include "utilities/pcm.h"

#include "hal/sys_hal.h"

#include "sinput_lib.h"
#include "sinput_lib_hid.h"

// Library fallbacks; overridden at init from the board's hoja config.
#define SINPUT_VID  0x2E8A // Raspberry Pi
#define SINPUT_PID  0x10C6 // Hoja Gamepad
#define SINPUT_NAME "SInput Gamepad"

// Helper function for checking if an SINPUT button is enabled
bool _si_enabled(uint8_t code)
{
    return (input_static.input_info[code].input_type > 0);
}

// Mechanical triggers, as reported when the mode started. Both mechanical: digital triggers only.
// One: hosts (SDL) can't tell one analog and one digital trigger, since one analog trigger makes
// both dual-stage and the digital one's click lands on a misc button. So both stay analog and the
// mechanical one's click is a full press on its axis.
static bool _si_mech_axis[2] = {false, false};

// The board's two touchpads are reported as the halves of one (hoja_config_s.sinput)
static bool _si_touch_halves = false;

// Which pad is that touchpad's first finger (0 the left, 1 the right), which were touched in the
// report before, and which are clicked
static uint8_t _si_touch_lead = 0;
static bool _si_touch_was[2] = {false, false};
static bool _si_touch_click[2] = {false, false};

void sinput_api_hook_set_rumble(sinput_stereo_rumble_s rumble)
{
    bool left_right = rumble.left.amplitude > rumble.right.amplitude ? false : true; 

    uint8_t amp = 0;
    bool brake = 0;

    if(left_right)
    {
        amp   = rumble.right.amplitude;
        brake = rumble.right.brake;
    }
    else 
    {
        amp   = rumble.left.amplitude;
        brake = rumble.left.brake;
    }

    pcm_erm_set(amp, brake);
}

void sinput_api_hook_set_haptics(sinput_stereo_haptics_s haptics)
{
    haptic_processed_s pair = {0};
    float a1_base = (float) (haptics.left.amplitude_1 > haptics.right.amplitude_1 ? haptics.left.amplitude_1 : haptics.right.amplitude_1);
    float a2_base = (float) (haptics.left.amplitude_2 > haptics.right.amplitude_2 ? haptics.left.amplitude_2 : haptics.right.amplitude_2);

    float amp_1 = a1_base > 0 ? (float) a1_base / (float) UINT16_MAX : 0;
    float amp_2 = a2_base > 0 ? (float) a2_base / (float) UINT16_MAX : 0;

    pair.hi_amplitude_fixed = pcm_amplitude_to_fixedpoint(amp_1);
    pair.lo_amplitude_fixed = pcm_amplitude_to_fixedpoint(amp_2);
    pair.hi_frequency_increment = pcm_frequency_to_fixedpoint_increment((float) haptics.left.frequency_1);
    pair.lo_frequency_increment = pcm_frequency_to_fixedpoint_increment((float) haptics.left.frequency_2);

    // SInput sends the state to hold, not a stream of grains
    pcm_direct_set(&pair);
}

void sinput_api_hook_set_player_leds(uint8_t player_number)
{
    tp_evt_s evt = {
        .evt = TP_EVT_PLAYERLED,
        .evt_playernumber = {.player_number=player_number}
    };
    transport_evt_cb(evt);

    tp_evt_s evt2 = {
        .evt = TP_EVT_CONNECTIONCHANGE,
        .evt_connectionchange = {.connection=TP_CONNECTION_CONNECTED}
    };
    transport_evt_cb(evt2);
}

void sinput_api_hook_set_joystick_rgb(uint32_t rgb_value)
{
    // Unused
}

bool sinput_api_hook_get_power(sinput_power_s *status)
{
    if (!status)
        return false;

    // USB-only / wired boards with no PMIC or fuel gauge: always report full + plugged.
    if (!battery_has_driver() && !fuelgauge_has_driver())
    {
        status->connection_status = SINPUT_CONNSTAT_PLUGGED_CHARGED;
        status->charge_percent = 100;
        return true;
    }

    battery_status_s bstat = {0};
    battery_get_status(&bstat);

    fuelgauge_status_s fstat = {0};
    fuelgauge_get_status(&fstat);

    if(bstat.connected)
    {
        if(bstat.charging)
        {
            status->connection_status = SINPUT_CONNSTAT_PLUGGED_CHARGING;
        }
        else if (bstat.plugged)
        {
            status->connection_status = SINPUT_CONNSTAT_PLUGGED_CHARGED;
        }
        else 
        {
            status->connection_status = SINPUT_CONNSTAT_UNPLUGGED;
        }
    }
    else 
    {
        status->connection_status = SINPUT_CONNSTAT_PLUGGED_NO_BATTERY;
    }

    if(fstat.connected)
    {
        status->charge_percent = fstat.percent;
    }
    else 
    {
        status->charge_percent = 100; // 100 Percent
    }

    return true;
}

bool sinput_api_hook_get_input(sinput_input_s *out)
{
    mapper_input_s input = mapper_get_input();

    out->buttons.south  = input.presses[SINPUT_CODE_SOUTH];
    out->buttons.east   = input.presses[SINPUT_CODE_EAST];
    out->buttons.west   = input.presses[SINPUT_CODE_WEST];
    out->buttons.north  = input.presses[SINPUT_CODE_NORTH];

    out->buttons.stick_left  = input.presses[SINPUT_CODE_LS];
    out->buttons.stick_right = input.presses[SINPUT_CODE_RS];

    out->buttons.start  = input.presses[SINPUT_CODE_START];
    out->buttons.select = input.presses[SINPUT_CODE_SELECT];
    out->buttons.guide  = input.presses[SINPUT_CODE_GUIDE];
    out->buttons.share  = input.presses[SINPUT_CODE_SHARE];

    bool dpad[4] = {input.presses[SINPUT_CODE_DOWN], input.presses[SINPUT_CODE_RIGHT],
                        input.presses[SINPUT_CODE_LEFT], input.presses[SINPUT_CODE_UP]};
    dpad_translate_input(dpad);

    out->buttons.down  = dpad[0];
    out->buttons.right = dpad[1];
    out->buttons.left  = dpad[2];
    out->buttons.up    = dpad[3];

    out->buttons.l_bumper  = input.presses[SINPUT_CODE_LB];
    out->buttons.r_bumper  = input.presses[SINPUT_CODE_RB];
    out->buttons.l_trigger = input.presses[SINPUT_CODE_LT];
    out->buttons.r_trigger = input.presses[SINPUT_CODE_RT];

    out->buttons.l_grip_1 = input.presses[SINPUT_CODE_LP_1];
    out->buttons.r_grip_1 = input.presses[SINPUT_CODE_RP_1];
    out->buttons.l_grip_2 = input.presses[SINPUT_CODE_LP_2];
    out->buttons.r_grip_2 = input.presses[SINPUT_CODE_RP_2];

    out->buttons.power = input.presses[SINPUT_CODE_MISC_3];

    out->buttons.l_touchpad = input.presses[SINPUT_CODE_TP_1];
    out->buttons.r_touchpad = input.presses[SINPUT_CODE_TP_2];
    _si_touch_click[0] = out->buttons.l_touchpad;
    _si_touch_click[1] = out->buttons.r_touchpad;

    out->triggers.left  = (_si_mech_axis[0] && out->buttons.l_trigger) ? 4095 : input.inputs[SINPUT_CODE_LT_ANALOG];
    out->triggers.right = (_si_mech_axis[1] && out->buttons.r_trigger) ? 4095 : input.inputs[SINPUT_CODE_RT_ANALOG];

    out->joysticks.left.x  = mapper_joystick_concat(0,input.inputs[SINPUT_CODE_LX_LEFT], input.inputs[SINPUT_CODE_LX_RIGHT]); 
    out->joysticks.left.y  = mapper_joystick_concat(0,input.inputs[SINPUT_CODE_LY_UP]  , input.inputs[SINPUT_CODE_LY_DOWN] ); 
    out->joysticks.right.x = mapper_joystick_concat(0,input.inputs[SINPUT_CODE_RX_LEFT], input.inputs[SINPUT_CODE_RX_RIGHT]); 
    out->joysticks.right.y = mapper_joystick_concat(0,input.inputs[SINPUT_CODE_RY_UP]  , input.inputs[SINPUT_CODE_RY_DOWN] ); 
    
    return true;
}

bool sinput_api_hook_get_motion(sinput_motion_s *out)
{
    static imu_data_s imu = {0};
    imu_access_safe(&imu);

    out->accel.x = imu.ax; 
    out->accel.y = imu.ay;
    out->accel.z = imu.az;

    out->gyro.x  = imu.gx;
    out->gyro.y  = imu.gy;
    out->gyro.z  = imu.gz; 

    out->timestamp_us = imu.timestamp;

    return true;
}

// A pad nothing touches reads 0 all through: its pressure is how a host tells a finger is down
static void _si_touchpad(const touchpad_data_s *pad, int16_t *x, int16_t *y, int16_t *pressure)
{
    *x = pad->touched ? pad->x : 0;
    *y = pad->touched ? pad->y : 0;
    *pressure = 0;
    if (pad->touched)
        *pressure = (int16_t)((pad->pressure > TOUCHPAD_PRESSURE_MAX) ? TOUCHPAD_PRESSURE_MAX
                                                                    : (pad->pressure ? pad->pressure : 1u));
}

// A pad's whole width on one half of a touchpad: the left half (side -1) or the right (side 1).
// Neither reaches the middle, so a host splitting the touchpad there never sees a finger cross.
static int16_t _si_touch_half_x(int16_t x, int side)
{
    const int32_t half = ((int32_t)x + (side * (TOUCHPAD_EDGE + 2))) / 2;
    return (int16_t)((half > TOUCHPAD_EDGE) ? TOUCHPAD_EDGE : half);
}

bool sinput_api_hook_get_touchpads(sinput_touchpads_s *out)
{
    touchpad_data_s left = {0};
    touchpad_data_s right = {0};
    if (!cb_hoja_read_touchpads(&left, &right))
        return false;

    _si_touchpad(&left, &out->left.x, &out->left.y, &out->left.pressure);
    _si_touchpad(&right, &out->right.x, &out->right.y, &out->right.pressure);

    // The two fingers of one touchpad: the left pad's on its left half, the right pad's on its right
    if (_si_touch_halves)
    {
        if (left.touched)
            out->left.x = _si_touch_half_x(out->left.x, -1);
        if (right.touched)
            out->right.x = _si_touch_half_x(out->right.x, 1);

        // Steam reads only the first finger of a touchpad SDL gives it (client of 2026-11-11), so
        // the first finger is the pad clicked, or else the pad touched last, and the other pad
        // again once that one lets go
        if (right.touched && _si_touch_click[1] && !_si_touch_click[0])
            _si_touch_lead = 1;
        else if (left.touched && _si_touch_click[0] && !_si_touch_click[1])
            _si_touch_lead = 0;
        else if (right.touched && (!_si_touch_was[1] || !left.touched))
            _si_touch_lead = 1;
        else if (left.touched && (!_si_touch_was[0] || !right.touched))
            _si_touch_lead = 0;
        _si_touch_was[0] = left.touched;
        _si_touch_was[1] = right.touched;

        if (_si_touch_lead)
        {
            const int16_t first[3] = {out->right.x, out->right.y, out->right.pressure};
            out->right.x = out->left.x;
            out->right.y = out->left.y;
            out->right.pressure = out->left.pressure;
            out->left.x = first[0];
            out->left.y = first[1];
            out->left.pressure = first[2];
        }
    }
    return true;
}

// A host asks for the features as it opens the gamepad, and SDL then looks for the reply in at most
// 100 reports, read one a millisecond. A handle opened a while before has a full queue by then (64
// reports on Windows), and with a thousand more a second arriving the reply was pushed out of it
// before SDL got that far: 2 times in 12 on a Steam Controller, which left SDL with a gamepad it had
// no driver for. For this long after the reply nothing else is sent, so the reply stays queued
// until it is read. Long enough for 64 reports read 3 ms apart.
#define SINPUT_FEATURES_REPLY_ID 0x02u
#define SINPUT_FEATURES_QUIET_US 200000u

static uint64_t _si_quiet_until_us = 0;

bool _core_sinput_get_generated_report(core_report_s *out)
{
    if (!sinput_api_generate_inputreport(out->data))
        return false;

    const bool reply = out->data[0] != SINPUT_INPUT_ID_INPUT;
    const uint64_t now_us = sys_hal_now_us();

    if (reply && (out->data[1] == SINPUT_FEATURES_REPLY_ID))
        _si_quiet_until_us = now_us + SINPUT_FEATURES_QUIET_US;
    else if (!reply && (now_us < _si_quiet_until_us))
        return false;

    out->reportformat=CORE_REPORTFORMAT_SINPUT;
    out->size=64; // 64 bytes including our report ID

    out->reliable = reply;
    return true;
}

static core_hid_device_t _sinput_hid_device = {
    .config_descriptor = NULL,
    .config_descriptor_len = 0,
    .hid_report_descriptor = NULL,
    .hid_report_descriptor_len = 0,
    .device_descriptor = NULL,
    .name = SINPUT_NAME,
    .pid = SINPUT_PID,
    .vid = SINPUT_VID,
};

/*------------------------------------------------*/

// Public Functions
bool core_sinput_init(core_params_s *params)
{
    params->transport_dev_mac[5] += 2;
    
    switch(params->transport_type)
    {
        case GAMEPAD_TRANSPORT_USB:
        params->core_pollrate_us = 1000;
        break;

        case GAMEPAD_TRANSPORT_BLUETOOTH:
        params->core_pollrate_us = 8000;
        break;

        case GAMEPAD_TRANSPORT_DONGLE:
        params->core_pollrate_us = 4000;
        break;

        // Unsupported transport methods
        default:
        return false;
    }

    const hoja_config_s *dev_cfg = hoja_config_get();
    if(dev_cfg && dev_cfg->device_name)
    {
        memset(_sinput_hid_device.name, 0, sizeof(_sinput_hid_device.name));
        strncpy(_sinput_hid_device.name, dev_cfg->device_name, sizeof(_sinput_hid_device.name) - 1u);
    }
    if(dev_cfg && dev_cfg->usb_vid) _sinput_hid_device.vid = dev_cfg->usb_vid;
    if(dev_cfg && dev_cfg->usb_pid) _sinput_hid_device.pid = dev_cfg->usb_pid;

    params->hid_device = &_sinput_hid_device;

    params->core_report_format    = CORE_REPORTFORMAT_SINPUT;
    params->core_report_generator = _core_sinput_get_generated_report;
    params->core_report_tunnel    = sinput_api_output_tunnel;

    const bool imu_available = imu_motion_enabled(CORE_REPORTFORMAT_SINPUT);

    const bool mech_l = hover_trigger_mechanical(0);
    const bool mech_r = hover_trigger_mechanical(1);
    const bool digital_triggers_only = mech_l && mech_r;
    _si_mech_axis[0] = mech_l && !digital_triggers_only;
    _si_mech_axis[1] = mech_r && !digital_triggers_only;

    sinput_hid_get_descriptor_params(
        &_sinput_hid_device.hid_report_descriptor, &_sinput_hid_device.hid_report_descriptor_len,
        &_sinput_hid_device.config_descriptor, &_sinput_hid_device.config_descriptor_len, 
        NULL, NULL
    );

    _sinput_hid_device.device_descriptor = (hoja_usb_device_descriptor_t *)sinput_hid_get_device_descriptor();

    // A board with touchpads has the pair
    touchpad_data_s pad_left = {0};
    touchpad_data_s pad_right = {0};
    const bool touchpads = cb_hoja_read_touchpads(&pad_left, &pad_right);
    _si_touch_halves = touchpads && dev_cfg && dev_cfg->sinput.touchpads_as_halves;

    sinput_device_cfg_s cfg = 
    {
        .buttons = 
        {
            .sewn = (_si_enabled(INPUT_CODE_SOUTH) || _si_enabled(INPUT_CODE_EAST) || _si_enabled(INPUT_CODE_WEST) || _si_enabled(INPUT_CODE_NORTH)),
            .dpad = (_si_enabled(INPUT_CODE_UP) || _si_enabled(INPUT_CODE_DOWN) || _si_enabled(INPUT_CODE_LEFT) || _si_enabled(INPUT_CODE_RIGHT)),
            .bumpers = (_si_enabled(INPUT_CODE_LB) || _si_enabled(INPUT_CODE_RB)),
            .triggers = (_si_enabled(INPUT_CODE_LT) || _si_enabled(INPUT_CODE_RT)),
            .grips_upper = (_si_enabled(INPUT_CODE_LP1) || _si_enabled(INPUT_CODE_RP1)),
            .grips_lower = (_si_enabled(INPUT_CODE_LP2) || _si_enabled(INPUT_CODE_RP2)),
            .start_select = (_si_enabled(INPUT_CODE_START) || _si_enabled(INPUT_CODE_SELECT)),
            .home = (_si_enabled(INPUT_CODE_HOME)),
            .share = (_si_enabled(INPUT_CODE_SHARE)),
            .power = (_si_enabled(INPUT_CODE_MISC3)),
        },
        .joysticks = 
        {
            .left = analog_static.axis_lx,
            .right = analog_static.axis_rx,
        },
        // Both triggers mechanical: digital triggers only, the host is told there's no analog
        .triggers =
        {
            .left = analog_static.axis_lt && !digital_triggers_only,
            .right = analog_static.axis_rt && !digital_triggers_only,
        },
        .touchpads =
        {
            .touchpad_left = touchpads,
            .touchpad_right = touchpads,
            // One touchpad with two fingers, and still a click for each pad
            .single_surface = _si_touch_halves,
        },
        .leds =
        {
            .player = true,
            .joystick = false,
        },
        .motion = 
        {
            .accelerometer = imu_available,
            .accelerometer_g_range = 8,
            .gyroscope = imu_available,
            .gyroscope_dps_range = 2000,
        },
        .polling_rate_us = params->core_pollrate_us,
        
        .rumble = (haptic_static.haptic_hd | haptic_static.haptic_sd),
        .gamepad_type = dev_cfg ? dev_cfg->sinput.gamepad_type : 0,
        .face_buttons_style = dev_cfg ? dev_cfg->sinput.face_buttons_style : 0,
        .gamepad_format = SINPUT_GAMEPAD_FORMAT_JOYPAD,
    };

    memcpy(cfg.mac_address, params->transport_dev_mac, 6);

    sinput_api_init(&cfg);

    if (imu_available)
    {
        imu_set_read_mode(IMU_MODE_STANDARD);
    }

    return transport_init(params);
}
