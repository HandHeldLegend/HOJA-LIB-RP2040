#include "utilities/sysmon.h"

#include "devices/battery.h"
#include "devices/fuelgauge.h"
#include "devices/rgb.h"

#include "utilities/crosscore_utils.h"
#include "hoja.h"
#include "board_config.h"

// SOC (%) at or below which an unplugged device begins critical shutdown.
// Sane default of 5%; boards may override via hoja_config_s.battery_shutdown_percent.
#define SYSMON_DEFAULT_SHUTDOWN_PERCENT 5

battery_status_s _sysbattery = {.connected=false, .charging=false, .plugged=false};
fuelgauge_status_s _sysfuel = {.connected=false, .percent=100};

// Critical power shutdown function
#define CRITICAL_SHUTDOWN_TIMEOUT_US 6500 * 1000 // 6.5 seconds
#define DISCONNECT_TIMEOUT_US 30 * 1000 * 1000 // 30 second timeout to shut down when disconnected
bool _shutdown_timeout_initiated = false;
// A hub's 5 V can dip under the PMIC's plugged threshold (the battery + ~135 mV) while it switches a
// port on. Shutting down on that strands the controller: ship mode waits for the input to fall under
// about 1.3 V, so it sits powered but stopped until the cable comes out. An unplug has to be read
// twice, a second apart, before it counts.
static bool _unplug_pending = false;
int  _shutdown_timeout_reset = 0;
bool _shutdown_lockout = false;
void sysmon_set_critical_shutdown(void);

void sysmon_init()
{
    battery_get_status(&_sysbattery);
    fuelgauge_get_status(&_sysfuel);
}

typedef enum
{
    SYSMON_EVT_UNPLUG,
    SYSMON_EVT_PLUG,
} sysmon_evt_t;

void _sysmon_event_handler(int evt)
{
    switch(evt)
    {
        // 5V source plugged
        case SYSMON_EVT_PLUG:

        break;

        // 5V source unplugged
        case SYSMON_EVT_UNPLUG:
        _shutdown_lockout = true;
        hoja_deinit(hoja_shutdown);
        break;
    }
}

void sysmon_shutdown()
{
    _shutdown_lockout = true;
}

void sysmon_task(uint64_t timestamp)
{
    if(_shutdown_lockout) return;

    if(!_sysbattery.connected) return;

    if(_shutdown_timeout_initiated)
    {
        static uint64_t critical_deadline_us = 0;

        if(_shutdown_timeout_reset == 1)
        {
            critical_deadline_us = timestamp + CRITICAL_SHUTDOWN_TIMEOUT_US;
            _shutdown_timeout_reset = 2;
        }

        if(timestamp >= critical_deadline_us)
        {
            _shutdown_lockout = true;
            hoja_deinit(hoja_shutdown);
        }

        // Do not run any other sysmon tasks
        // during critical power shutdown
        return;
    }

    static bool flipflop = false;

    static battery_status_s tmp_battery;
    static fuelgauge_status_s tmp_fuel;

    // Flip between updating battery and fuel gauge status (an unplug waiting to be confirmed reads
    // the battery every time)
    if(flipflop || _unplug_pending)
    {
        battery_update_status();
        battery_get_status(&tmp_battery);
    }
    else
    {
        fuelgauge_update_status();
        fuelgauge_get_status(&tmp_fuel);
    }
    flipflop = !flipflop;

    // PMIC is functional
    if(tmp_battery.connected)
    {
        if(_sysbattery.plugged && !tmp_battery.plugged)
        {
            if(_unplug_pending)
            {
                // UNPLUG EVENT
                _sysmon_event_handler(SYSMON_EVT_UNPLUG);
                return;
            }
            _unplug_pending = true;
            return;
        }
        else if(!_sysbattery.plugged && tmp_battery.plugged)
        {
            // PLUG EVENT
            _sysmon_event_handler(SYSMON_EVT_PLUG);
        }

        _unplug_pending = false;
        _sysbattery = tmp_battery;
    }

    // PMIC and Fuel Gauge need to be present to
    // utilize the fuel gauge status
    if(tmp_battery.connected && tmp_fuel.connected)
    {
        _sysfuel = tmp_fuel;

        // Shut down at/below the configured SOC threshold. The gauge's 0%
        // already includes margin (Terminate Voltage + learned load-spike
        // delta), so a low threshold still leaves headroom for an orderly
        // shutdown.
        const hoja_config_s *cfg = hoja_config_get();
        uint8_t shutdown_percent = (cfg && cfg->battery_shutdown_percent)
                                 ? cfg->battery_shutdown_percent
                                 : SYSMON_DEFAULT_SHUTDOWN_PERCENT;

        if(_sysfuel.percent <= shutdown_percent && !_sysbattery.plugged)
        {
            sysmon_set_critical_shutdown();
        }
    }
}

void sysmon_set_critical_shutdown(void)
{
    if(_shutdown_timeout_initiated) return;

    rgb_set_idle(true);
    rgb_set_pulsing(COLOR_RED);

    _shutdown_timeout_initiated = true;
    _shutdown_timeout_reset = 1;
}