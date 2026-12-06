#ifndef SETTINGS_SHARED_TYPES_H
#define SETTINGS_SHARED_TYPES_H

#include <stdint.h>
#include <stdbool.h>

typedef enum 
{
    CFG_BLOCK_GAMEPAD, 
    CFG_BLOCK_HOVER, 
    CFG_BLOCK_ANALOG, 
    CFG_BLOCK_RGB, 
    CFG_BLOCK_TRIGGER, 
    CFG_BLOCK_IMU, 
    CFG_BLOCK_HAPTIC, 
    CFG_BLOCK_USER, 
    CFG_BLOCK_INPUT,
    CFG_BLOCK_WLAN,
    CFG_BLOCK_MAX,
} cfg_block_t;

#define CFG_BLOCK_GAMEPAD_VERSION   0x14

// Remap config is replaced by hover cfg
#define CFG_BLOCK_HOVER_VERSION     0x15

#define CFG_BLOCK_ANALOG_VERSION    0x13 
#define CFG_BLOCK_RGB_VERSION       0x12

// Reserved for later use now
#define CFG_BLOCK_TRIGGER_VERSION   0x11

// 0x13 added imu_mode_disable_mask; 0x12 configs migrate without losing calibration
#define CFG_BLOCK_IMU_VERSION       0x13
#define CFG_BLOCK_IMU_VERSION_PREV  0x12
#define CFG_BLOCK_HAPTIC_VERSION    0x11
#define CFG_BLOCK_USER_VERSION      0x11

#define CFG_BLOCK_INPUT_VERSION     0x14

// The Wii profiles live in space that used to be reserved, so they get their own version byte
// instead of bumping CFG_BLOCK_INPUT_VERSION (which would reset every other profile).
#define CFG_INPUT_WII_PROFILE_VERSION 0x03

#define CFG_BLOCK_SWITCHPAIR_VERSION 0x10
#define CFG_BLOCK_WLAN_VERSION      0x10

typedef enum 
{
    GAMEPAD_CMD_REFRESH, 
    GAMEPAD_CMD_RESET_TO_BOOTLOADER, 
    GAMEPAD_CMD_ENABLE_BLUETOOTH_UPLOAD, 
    GAMEPAD_CMD_SAVE_ALL = 0xFF, 
} gamepad_cmd_t;

typedef enum 
{
    MAPPER_CMD_REFRESH, 
    MAPPER_CMD_DEFAULT_ALL,
    MAPPER_CMD_DEFAULT_SWITCH,
    MAPPER_CMD_DEFAULT_XINPUT,
    MAPPER_CMD_DEFAULT_SNES,
    MAPPER_CMD_DEFAULT_N64,
    MAPPER_CMD_DEFAULT_GAMECUBE,
    MAPPER_CMD_DEFAULT_SINPUT,
    MAPPER_CMD_WEBUSB_SWITCH,
    MAPPER_CMD_WEBUSB_XINPUT,
    MAPPER_CMD_WEBUSB_SNES,
    MAPPER_CMD_WEBUSB_N64,
    MAPPER_CMD_WEBUSB_GAMECUBE,
    MAPPER_CMD_WEBUSB_SINPUT,
    MAPPER_CMD_DEFAULT_WII_NUNCHUK,
    MAPPER_CMD_DEFAULT_WII_CLASSIC,
    MAPPER_CMD_DEFAULT_WII_SIDEWAYS,
    MAPPER_CMD_WEBUSB_WII_NUNCHUK,
    MAPPER_CMD_WEBUSB_WII_CLASSIC,
    MAPPER_CMD_WEBUSB_WII_SIDEWAYS,
} mapper_cmd_t;

typedef enum 
{
    ANALOG_CMD_REFRESH, 
    ANALOG_CMD_CALIBRATE_START, 
    ANALOG_CMD_CALIBRATE_STOP, 
    ANALOG_CMD_CAPTURE_JOYSTICK_LEFT, 
    ANALOG_CMD_CAPTURE_JOYSTICK_RIGHT,
} analog_cmd_t;

typedef enum 
{
    RGB_CMD_REFRESH, 
} rgb_cmd_t;

typedef enum 
{
    IMU_CMD_REFRESH, 
    IMU_CMD_CALIBRATE_START, 
} imu_cmd_t;

typedef enum 
{
    HAPTIC_CMD_REFRESH, 
    HAPTIC_CMD_TEST_STRENGTH, 
} haptic_cmd_t;

typedef enum
{
    WLAN_CMD_REFRESH,
    WLAN_CMD_CLEAR, // Forget the home network: name and password
} wlan_cmd_t;

typedef void (*setting_callback_t)(const uint8_t *data, uint16_t size);
typedef void (*command_confirm_t)(cfg_block_t, uint8_t, uint8_t*, uint32_t);
typedef void (*webreport_cmd_confirm_t)(
    uint8_t block, uint8_t command, bool success, 
    uint8_t* data, uint32_t size);

#pragma pack(push, 1)

typedef struct 
{
    uint8_t user_config_version;
    uint8_t user_name[24];
    uint8_t reserved[39];
} userConfig_s;

typedef struct 
{
    uint8_t     haptic_config_version;
    uint8_t     haptic_strength;
    uint8_t     haptic_triggers;
    uint8_t     reserved[5];
} hapticConfig_s;

// Sensitivity stored as percent units: 100 = 1.00x. Valid range 50..200 (0.50x..2.00x).
#define IMU_SENSITIVITY_MIN     50
#define IMU_SENSITIVITY_MAX     200
#define IMU_SENSITIVITY_UNITY   100
#define IMU_GYRO_SENSITIVITY_DEFAULT    120
#define IMU_ACCEL_SENSITIVITY_DEFAULT   100

typedef struct 
{
    uint8_t     imu_config_version;
    int8_t      imu_a_gyro_offsets[3];
    int8_t      imu_a_accel_config[3];
    int8_t      imu_b_gyro_offsets[3];
    int8_t      imu_b_accel_config[3];
    uint8_t     imu_disabled;
    uint8_t     imu_gyro_sensitivity[3];   // X, Y, Z — default 120 (1.20x)
    uint8_t     imu_accel_sensitivity[3];  // X, Y, Z — default 100 (1.00x)
    uint16_t    imu_mode_disable_mask;     // Bit n set = motion off in core_reportformat_t n
    uint8_t     reserved[10];
} imuConfig_s;

_Static_assert(sizeof(imuConfig_s) == 32, "imuConfig_s must remain 32 bytes");

// Trigger config is now unused
// We can safely use this later for other
// data
typedef struct 
{
    uint8_t reserved[64];
} triggerConfig_s;

typedef struct 
{
    uint8_t dpad_config_version;
    uint8_t socd_type;
    uint16_t dpad_deadzone;
} dpadConfig_s;

typedef struct 
{
    float in_angle;
    float out_angle;
    float deadzone;
    float in_distance;
    float out_distance;
    uint8_t enabled;
} joyConfigSlot_s;

#define JOY_CFG_SIZE sizeof(joyConfigSlot_s)

// Exponential stick curve: stored as offset uint8 (1..251).
// User sensitivity 50..300 maps to exponent 0.50..3.00 via (stored + 49) / 100.
// 1 -> 50 (0.50), 51 -> 100 (1.00), 251 -> 300 (3.00).
#define ANALOG_EXP_STORED_MIN       1
#define ANALOG_EXP_STORED_MAX       251
#define ANALOG_EXP_STORED_DEFAULT   51   // 100 (1.00)
#define ANALOG_EXP_SENSITIVITY_OFFSET 49
#define ANALOG_EXP_SENSITIVITY_MIN  50
#define ANALOG_EXP_SENSITIVITY_MAX  300
#define ANALOG_EXP_SENSITIVITY_DEFAULT 100

typedef struct 
{
        uint8_t     analog_config_version; 
        uint8_t     analog_calibration_set;
        uint16_t    lx_invert : 1; 
        uint16_t    lx_center : 15; 
        uint16_t    ly_invert : 1;
        uint16_t    ly_center : 15;
        uint16_t    rx_invert : 1;
        uint16_t    rx_center : 15;
        uint16_t    ry_invert : 1;
        uint16_t    ry_center : 15; 
        joyConfigSlot_s  joy_config_l[16]; // SIZE=21
        joyConfigSlot_s  joy_config_r[16]; // SIZE=21
        uint16_t    l_deadzone; 
        uint16_t    r_deadzone; 
        uint8_t     l_snapback_type;
        uint8_t     r_snapback_type;
        uint16_t    l_deadzone_outer; 
        uint16_t    r_deadzone_outer; 
        uint16_t    l_snapback_intensity; 
        uint16_t    r_snapback_intensity;
        uint8_t     l_exp_scaler; // Offset-encoded exponent (see ANALOG_EXP_*)
        uint8_t     r_exp_scaler;
        uint8_t     reserved[326];
} analogConfig_s; // 1024 bytes

#define ACFGSIZE sizeof(analogConfig_s)

#define RGB_BRIGHTNESS_MAX 4096

typedef struct 
{
    uint8_t     rgb_config_version;
    uint8_t     rgb_mode;
    uint16_t    rgb_speed; // RGB Speed in ms
    uint32_t    rgb_colors[32]; // Store 32 RGB colors
    uint16_t    rgb_brightness; // 4096 range
    uint8_t     rgb_idle_glow;
    uint8_t     reserved[121];
} rgbConfig_s;

typedef struct 
{
    uint8_t  gamepad_config_version;
    uint8_t  gamepad_default_mode; // Default when wired (or no battery): core_reportformat_t value, or Auto
    uint8_t  gamepad_mac_address[6]; // Device BASE MAC Address
    uint32_t gamepad_color_body;
    uint32_t gamepad_color_buttons;
    uint32_t gamepad_color_grip_left;
    uint32_t gamepad_color_grip_right;
    uint8_t  host_mac_switch[6];    // Mac address of the Switch we are paired to
    uint8_t  host_mac_sinput[6];    // Mac address of the SInput device we are paired to
    uint8_t  webusb_enable_popup;   // Whether or not the WebUSB toast should show
    uint16_t wlan_dongle_key;       // WLAN dongle pairing pin (0000-9999)
    uint8_t  host_mac_wii[6];       // Mac address of the Wii we are paired to
    uint8_t  gamepad_default_wireless; // Default on battery: SWPRO, SINPUT, WII, or Auto
    uint8_t  gamepad_defaults_split;   // GAMEPAD_DEFAULTS_SPLIT once the default is split in two
    uint8_t  reserved[17];
} gamepadConfig_s;

_Static_assert(sizeof(gamepadConfig_s) == 64, "gamepadConfig_s must remain 64 bytes");

// Calibration data used for analog inputs (non-joystick)
typedef struct 
{
    uint16_t invert : 1;
    uint16_t min : 15;
    uint16_t max;
} hoverSlot_s;

#define HOVER_SLOT_SIZE sizeof(hoverSlot_s)

typedef struct 
{
    uint8_t hover_config_version;
    uint8_t hover_calibration_set;
    hoverSlot_s config[36]; // SIZE=4
    uint8_t reserved[110];
} hoverConfig_s;

// Input config replaces our remap config
// It also now contains information for when it will be used
// for analog to digital or digital to analog inputs
typedef struct
{
    uint16_t output_mode : 3; // 0=default, 1=rapid trigger, 2=threshold
    uint16_t static_output : 13; // Output that is used when this input is pressed
    uint16_t threshold_delta; // Either a threshold for digital press or a delta for rapid trigger
    int8_t output_code; // Code for what this outputs or is assigned to
} inputConfigSlot_s;

#define INPUT_SLOT_SIZE sizeof(input_cfg_s) 

typedef struct 
{
    uint8_t input_config_version;
    inputConfigSlot_s input_profile_switch[36]; // SIZE=5
    inputConfigSlot_s input_profile_xinput[36]; // SIZE=5
    inputConfigSlot_s input_profile_snes[36]; // SIZE=5
    inputConfigSlot_s input_profile_n64[36]; // SIZE=5
    inputConfigSlot_s input_profile_gamecube[36]; // SIZE=5
    inputConfigSlot_s input_profile_sinput[36]; // SIZE=5
    inputConfigSlot_s input_profile_wii_nunchuk[36]; // SIZE=5 (was input_profile_reserved_2)
    inputConfigSlot_s input_profile_wii_classic[36]; // SIZE=5
    inputConfigSlot_s input_profile_wii_sideways[36]; // SIZE=5
    uint8_t wii_profile_version; // CFG_INPUT_WII_PROFILE_VERSION once the Wii profiles hold defaults
    // Set aside for a future motion-input table (gestures detected from the IMU, bound like
    // buttons): every 36-slot profile above is full of physical inputs
    uint8_t reserved[426];
} inputConfig_s;

_Static_assert(sizeof(inputConfig_s) == 2048, "inputConfig_s must remain 2048 bytes");

typedef struct
{
    uint8_t switchpair_config_version;
    uint8_t link_key[16];
    uint8_t reserved[47];
} switchpairConfig_s;

// wlanConfig_s.flags
#define WLAN_FLAG_HOME_ENABLED  0x01 // Join the home network when no HOJA dongle is around
#define WLAN_FLAG_HAS_PASSWORD  0x02 // Read only: a password is stored (it is never read back)
#define WLAN_FLAG_KEEP_PASSWORD 0x04 // Write only: keep the stored password, ignore the field

// The home network, for HHL Gamepad WLAN on a PC. The password is write-only: reads return it blank.
typedef struct
{
    uint8_t wlan_config_version;
    uint8_t flags;
    char    ssid[33];      // Up to 32 bytes, NUL terminated
    char    password[65];  // 8-63 character passphrase or 64 hex digits, NUL terminated; empty = open
} wlanConfig_s;



#pragma pack(pop)

// Byte sizes of our various blocks
#define GAMEPAD_CFB_SIZE    sizeof(gamepadConfig_s) // 64
// Remap config is depreciated and replace this block with hover Config
// #define REMAP_CFB_SIZE      sizeof(remapConfig_s) // 256
#define HOVER_CFB_SIZE      sizeof(hoverConfig_s) // 256

#define RGB_CFB_SIZE        sizeof(rgbConfig_s) // 256
#define ANALOG_CFB_SIZE     sizeof(analogConfig_s) // 1024

// Trigger config is replaced and space is simply reserved
#define TRIGGER_CFB_SIZE    sizeof(triggerConfig_s) // 64

#define IMU_CFB_SIZE        sizeof(imuConfig_s) // 32
#define HAPTIC_CFB_SIZE     sizeof(hapticConfig_s) 
#define USER_CFB_SIZE       sizeof(userConfig_s) // 64
// Battery cfb was never used. Replace with more useful data
// #define BATTERY_CFB_SIZE    sizeof(batteryConfig_s) // 16
#define INPUT_CFB_SIZE      sizeof(inputConfig_s) // 2048

#define SWITCHPAIR_CFB_SIZE sizeof(switchpairConfig_s) // 64
#define WLAN_CFB_SIZE       sizeof(wlanConfig_s)       // 100

// Byte size of all combined blocks
#define TOTAL_CFB_SIZE (GAMEPAD_CFB_SIZE+HOVER_CFB_SIZE+RGB_CFB_SIZE+\
                        ANALOG_CFB_SIZE+TRIGGER_CFB_SIZE+IMU_CFB_SIZE+HAPTIC_CFB_SIZE+\
                        USER_CFB_SIZE+INPUT_CFB_SIZE+SWITCHPAIR_CFB_SIZE+WLAN_CFB_SIZE)

                        

#endif