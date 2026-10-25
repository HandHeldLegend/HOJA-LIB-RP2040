#include "board_config.h"

#if defined(HOJA_BATTERY_DRIVER) && (HOJA_BATTERY_DRIVER == BATTERY_DRIVER_BQ25180)

#include "drivers/battery/bq25180.h"
#include "devices/battery.h"
#include "hoja.h"
#include "hal/i2c_hal.h"
#include "hal/sys_hal.h"
#include "hal/mutex_hal.h"

#define BQ25180_SLAVE_ADDRESS 0x6A

#define BQ25180_REG_STATUS_0    0x0
#define BQ25180_REG_STATUS_1    0x1
#define BQ25180_REG_SHIP_RST    0x9
#define BQ25180_REG_SYS_REG     0xA
#define BQ25180_REG_ICHG_CTRL   0x4
#define BQ25180_REG_CHARGECTRL0 0x5
#define BQ25180_REG_IC_CTRL     0x7
#define BQ25180_REG_TMR_ILIM    0x8

// Holding the power button this long makes the charger power-cycle everything, however stuck the
// firmware is (a battery pull without opening the controller). Longer than any firmware hold.
#define BQ25180_SHIP_RST_PUSH_RESET 0b00001001 // Long press = hardware reset, push button on
#define BQ25180_MR_LPRESS_15S       0b10000000
#define BQ25180_MR_LPRESS_MASK      0b11000000
#define BQ25180_VINDPM_MASK         0b00001100 // CHARGECTRL0 VINDPM_1:0 (reset 11, off)
#define BQ25180_VINDPM_4V5          0b00000100
#define BQ25180_REG_MASK_ID     0xC

#define BQ25180_ICHG_CHG_DIS    0x80 // ICHG_CTRL bit 7: 1 = charging disabled

#define BQ25180_I2C_TIMEOUT_US  32000
// Time for the BAT node to settle after a charge enable/disable before BUVLO
// reflects the new state. Only paid twice, during init.
#define BQ25180_BUVLO_SETTLE_MS 25

typedef struct
{
    union
    {
        struct 
        { 
            uint8_t vin_power_good : 1;
            uint8_t thermal_regulation_active : 1;
            uint8_t vindpm_mode_active : 1;
            uint8_t vdppm_active_stat : 1;
            uint8_t ilim_active_stat : 1;
            uint8_t charge_stat : 2;
            uint8_t ts_open_stat : 1;
        };
        uint8_t status;
    };
} bq25180_status_0_s;

typedef struct
{
    union
    {
        struct 
        { 
            uint8_t wake2_flag : 1;
            uint8_t wake1_flag : 1;
            uint8_t safety_tmr_fault_flag : 1;
            uint8_t ts_status : 2;
            uint8_t reserved : 1;
            uint8_t buvlo_status : 1;
            uint8_t vin_ovp_status : 1;
        };
        uint8_t status;
    };
} bq25180_status_1_s;

static bool _charge_disabled = false;
static battery_pack_t _bq25180_pack_state = BATTERY_PACK_UNKNOWN;

// The board's hoja_config_s embeds our config as `.battery` (shaped by the
// HOJA_BATTERY_DRIVER gate). Read it straight from the global config.
static inline const bq25180_cfg_s *_cfg(void)
{
    const hoja_config_s *c = hoja_config_get();
    return c ? &c->battery : NULL;
}

static inline uint8_t _bus(void)
{
    const bq25180_cfg_s *cfg = _cfg();
    return cfg ? cfg->i2c_instance : 0;
}

static bool _reg_read(uint8_t reg, uint8_t *out)
{
    return i2c_hal_write_read_timeout_us(_bus(), BQ25180_SLAVE_ADDRESS, &reg, 1, out, 1, BQ25180_I2C_TIMEOUT_US) == 1;
}

static bool _reg_write(uint8_t reg, uint8_t value)
{
    const uint8_t write[2] = {reg, value};
    return i2c_hal_write_timeout_us(_bus(), BQ25180_SLAVE_ADDRESS, write, 2, false, BQ25180_I2C_TIMEOUT_US) == 2;
}

// Hardware presence detection (internal). Folded into init() rather than
// exposed as a separate driver entry point.
static bool bq25180_is_present(void)
{
    uint8_t i2c = _bus();

    uint8_t _getstatus[1] = {BQ25180_REG_MASK_ID};
    uint8_t _readstatus[1] = {0x00};
    int ret = i2c_hal_write_read_timeout_us(i2c, BQ25180_SLAVE_ADDRESS, _getstatus, 1, _readstatus, 1, 32000);

    if(ret==1)
    {
        return true;
    }
    // Communication failure with PMIC
    else return false;
}

battery_status_s battery_driver_get_status(void)
{
    uint8_t i2c = _bus();

    static battery_status_s status = {0};

    bq25180_status_0_s this_status_0 = {0};
    bq25180_status_1_s this_status_1 = {0};

    uint8_t _getstatus[1] = {BQ25180_REG_STATUS_0};
    uint8_t _readstatus[1] = {0};
    int ret = i2c_hal_write_read_timeout_us(i2c, BQ25180_SLAVE_ADDRESS, _getstatus, 1, _readstatus, 1, 1000);

    if(ret==1)
    {
        status.connected = true;

        this_status_0.status = _readstatus[0];
        
        // First, get our plug status
        if(this_status_0.vin_power_good)
        {
            status.plugged = true;
        }
        else
        {
            status.plugged = false;
        }

        // Process any changes to status
        switch(this_status_0.charge_stat)
        {
            case 0b00:
                // We only get this status while charging is enabled
                status.charging = false;
            break;

            case 0b01:
            case 0b10:
                // Reset charging_done
                status.charging_done = false;
                status.charging = true;
            break;

            case 0b11:
                if(_charge_disabled)
                {
                    status.charging = false;
                }
                else
                {
                    status.charging_done = true;
                    status.charging = false;
                }
            break;
        }   
    }
    
    return status;
}

static bool bq25180_set_source(battery_source_t source)
{
    uint8_t i2c = _bus();

    // Push button: a 15 s hold power-cycles the controller
    const uint8_t write1[2] = {BQ25180_REG_SHIP_RST, BQ25180_SHIP_RST_PUSH_RESET};
    int ret1 = i2c_hal_write_timeout_us(i2c, BQ25180_SLAVE_ADDRESS, write1, 2, false, BQ25180_I2C_TIMEOUT_US);
    (void)ret1;

    uint8_t tmr_ilim = 0;
    if (_reg_read(BQ25180_REG_TMR_ILIM, &tmr_ilim))
        _reg_write(BQ25180_REG_TMR_ILIM, (uint8_t)((tmr_ilim & ~BQ25180_MR_LPRESS_MASK) | BQ25180_MR_LPRESS_15S));


    // We want to disable the onboard regulation
    // SYS_REG_CTRL_2:0 set as 111 will set as Pass-Through 
    uint8_t new_source = 0b11100000;

    // We will enable the I2C watchdog.
    // This ensures that if there's a freeze or lockup, we will reboot.
    //new_source |= 0b10;

    // Disable VDPPM (set VPPM_DIS bit) to allow charger operation with lower voltage input.
    // 15 seconds is the timeout
    new_source |= 0b1;

    switch(source)
    {   
        case BATTERY_SOURCE_EXTERNAL: // Picking external only isn't supported.
        case BATTERY_SOURCE_AUTO:
        new_source |= 0b0000; // Automatically choose Battery or VIN
        break;

        case BATTERY_SOURCE_BATTERY:
        new_source |= 0b0100; // ONLY power from Battery
        break;
    }

    uint8_t write[2] = {BQ25180_REG_SYS_REG, new_source};

    int ret = i2c_hal_write_timeout_us(i2c, BQ25180_SLAVE_ADDRESS, write, 2, false, BQ25180_I2C_TIMEOUT_US);

    if(ret==2) return true; 

    return false;
}

// Input voltage limit (VINDPM) at 4.5 V, off from reset. A weak port or hub sags under load, and once
// it is under the battery + ~135 mV the PMIC reads it as unplugged; with the limit the PMIC draws only
// what keeps the input at 4.5 V, and the battery covers the rest. Not with no pack fitted: then
// nothing could cover it.
static bool bq25180_set_vindpm(void)
{
    uint8_t ctrl0 = 0;
    if (!_reg_read(BQ25180_REG_CHARGECTRL0, &ctrl0))
        return false;
    ctrl0 = (uint8_t)((ctrl0 & ~BQ25180_VINDPM_MASK) | BQ25180_VINDPM_4V5);
    return _reg_write(BQ25180_REG_CHARGECTRL0, ctrl0);
}

// Toggle charging via ICHG_CTRL bit 7, preserving the current rate code.
static bool _charge_enable_set(uint8_t ichg_ctrl, bool enable)
{
    uint8_t value = enable ? (ichg_ctrl & (uint8_t)~BQ25180_ICHG_CHG_DIS)
                           : (ichg_ctrl | BQ25180_ICHG_CHG_DIS);
    return _reg_write(BQ25180_REG_ICHG_CTRL, value);
}

// Let the BAT node settle, then sample BUVLO out of STATUS_1.
static bool _buvlo_read_settled(bool *out)
{
    sys_hal_sleep_ms(BQ25180_BUVLO_SETTLE_MS);

    uint8_t st1 = 0;
    if (!_reg_read(BQ25180_REG_STATUS_1, &st1))
        return false;

    bq25180_status_1_s status_1 = {.status = st1};
    *out = status_1.buvlo_status ? true : false;
    return true;
}

// Battery pack detection, per TI: sample BUVLO with charging enabled, then
// again with charging disabled. A real pack holds the BAT node up either way,
// so BUVLO reads the same across the toggle; with nothing on BAT the rail
// follows the charger and the bit changes. ICHG_CTRL is left as it was found —
// init() applies the final charge configuration after this runs.
//
// If any step of the sequence fails the result is UNKNOWN, never a guess: the
// caller is told detection did not complete rather than being handed an answer
// that looks positive.
static battery_pack_t bq25180_probe_pack_state(void)
{
    uint8_t ichg_ctrl = 0;
    if (!_reg_read(BQ25180_REG_ICHG_CTRL, &ichg_ctrl))
        return BATTERY_PACK_UNKNOWN;

    bool buvlo_charging = false;
    bool buvlo_idle = false;

    bool ok = _charge_enable_set(ichg_ctrl, true)
           && _buvlo_read_settled(&buvlo_charging)
           && _charge_enable_set(ichg_ctrl, false)
           && _buvlo_read_settled(&buvlo_idle);

    if (!_reg_write(BQ25180_REG_ICHG_CTRL, ichg_ctrl))
        return BATTERY_PACK_UNKNOWN; // Could not restore; do not trust the reads

    if (!ok)
        return BATTERY_PACK_UNKNOWN;

    return (buvlo_charging == buvlo_idle) ? BATTERY_PACK_PRESENT
                                          : BATTERY_PACK_ABSENT;
}

// No battery pack: pass-through SYS, charging off, TS faults suppressed.
// Skips SHIP_RST — that write glitches some wired-only USB setups.
static bool bq25180_configure_external_power(void)
{
    uint8_t i2c = _bus();

    const uint8_t ic_ctrl[2] = {BQ25180_REG_IC_CTRL, 0x07};
    if (i2c_hal_write_timeout_us(i2c, BQ25180_SLAVE_ADDRESS, ic_ctrl, 2, false, 32000) != 2)
        return false;

    const uint8_t sys_reg[2] = {BQ25180_REG_SYS_REG, 0b11100001};
    if (i2c_hal_write_timeout_us(i2c, BQ25180_SLAVE_ADDRESS, sys_reg, 2, false, 32000) != 2)
        return false;

    _charge_disabled = true;
    const uint8_t ichg[2] = {BQ25180_REG_ICHG_CTRL, 0b10000101};
    if (i2c_hal_write_timeout_us(i2c, BQ25180_SLAVE_ADDRESS, ichg, 2, false, 32000) != 2)
        return false;

    return true;
}

bool battery_driver_set_charge_rate(uint16_t rate_ma)
{
    uint8_t i2c = _bus();

    // Default is 0x5
    uint8_t code = 0x5;
    uint16_t rate = rate_ma;

    uint8_t write[2] = {BQ25180_REG_ICHG_CTRL, code};

    if(!rate_ma) // Charging disabled
    {
        _charge_disabled = true;
        write[1] = 0b10000101;

        int ret = i2c_hal_write_timeout_us(i2c, BQ25180_SLAVE_ADDRESS, write, 2, false, BQ25180_I2C_TIMEOUT_US);
        if(ret==2) 
        {
            return true;
        }
        else 
        {
            return false;
        }
    }
    else
    {
        _charge_disabled = false;
        if (rate_ma <= 35)
        {
            // CODE + 5 = rate
            code = rate - 5;
            write[1] = code;
        }
        else
        {
            if (rate > 350) // Safety cap at 350mA charge rate
            {
                rate = 350;
            }

            // 40 + ((CODE-31)*10) = rate
            code = ((rate - 40) / 10) + 31;
            write[1] = code;

            int ret = i2c_hal_write_timeout_us(i2c, BQ25180_SLAVE_ADDRESS, write, 2, false, BQ25180_I2C_TIMEOUT_US);
            if(ret==2) 
            {
                return true;
            }
            else 
            {
                return false;
            }
            
        }
    }

    // Should never reach here... 
    return false;
}

bool battery_driver_set_ship_mode(void)
{
    uint8_t i2c = _bus();

    // Ship mode with wake on button press/adapter insert; the long-press reset stays on
    const uint8_t write[2] = {BQ25180_REG_SHIP_RST, 0b01000000 | BQ25180_SHIP_RST_PUSH_RESET};

    // A bus that never frees must not hang the shutdown: give up and let the caller reboot
    int ret = -1;
    for(int attempt = 0; attempt < 20 && ret < 0; attempt++)
    {
        ret = i2c_hal_write_timeout_us(i2c, BQ25180_SLAVE_ADDRESS, write, 2, false, 16000);
    }

    return ret == 2;
}

bool battery_driver_init(void)
{
    const bq25180_cfg_s *cfg = _cfg();

    // Misconfiguration guard: a board that selected this driver must supply
    // its config. (cfg fields like i2c_instance==0 / charge_rate_ma==0 are
    // intentionally valid, so they are not asserted here.)
    if(cfg == NULL) return false;

    // Bail out if the PMIC isn't responding on the bus.
    if(!bq25180_is_present()) return false;

    sys_hal_sleep_ms(100);

    _bq25180_pack_state = bq25180_probe_pack_state();

    // Only a positive "no pack" switches the PMIC to external-power mode.
    // UNKNOWN takes the normal path, since cutting charging on a device that
    // does have a pack is the worse outcome.
    if (_bq25180_pack_state == BATTERY_PACK_ABSENT)
    {
        if (!bq25180_configure_external_power())
            return false;
    }
    else
    {
        bq25180_set_source(BATTERY_SOURCE_AUTO);
        battery_driver_set_charge_rate(cfg->charge_rate_ma);
        bq25180_set_vindpm();
    }
    return true;
}

const char *battery_driver_part_code(void)
{
    return "BQ25180";
}

battery_pack_t battery_driver_pack_state(void)
{
    return _bq25180_pack_state;
}

#endif // HOJA_BATTERY_DRIVER == BATTERY_DRIVER_BQ25180