#pragma once
// Build-time settings. Override with build flags, e.g. in platformio.ini:
//   build_flags = ${env.build_flags} -DTESY_PASSWORD=\"my-secret\"

// Password of the setup access point (tesy-esp32-XXXX) and of OTA updates.
// WPA2 needs at least 8 characters.
#ifndef TESY_PASSWORD
#define TESY_PASSWORD "tesyesp32"
#endif

#define FW_VERSION "1.1.0"
