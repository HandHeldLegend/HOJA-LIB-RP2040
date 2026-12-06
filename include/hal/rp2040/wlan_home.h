#ifndef WLAN_HOME_H
#define WLAN_HOME_H

// WLAN on the home network, for HHL Gamepad WLAN on a PC (see wlan_home.c). The WLAN transport
// looks for a HOJA dongle first and comes here when a scan finds none but finds the home network.

#include <stdbool.h>
#include <stdint.h>

#include "cores/cores.h"

// A home network is set and turned on in the config app
bool wlan_home_configured(void);
// Whether a scanned network is the home one
bool wlan_home_is_ssid(const char *ssid, uint8_t len);

bool wlan_home_start(core_params_s *params);
void wlan_home_stop(void);
void wlan_home_set_params(core_params_s *params);

// A mode the owning PC asked for (once each): SInput, XInput or Slippi
bool wlan_home_take_mode(core_reportformat_t *format);

// A PC has opened the gamepad since power-up
bool wlan_home_was_opened(void);
// It was opened, and no PC has had it for a while: power off
bool wlan_home_idle(uint64_t now_us);

// False once the home network has been unreachable for a while: look for a dongle again
bool wlan_home_task(uint64_t now_us);

#endif
