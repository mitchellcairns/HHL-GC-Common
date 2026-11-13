#ifndef SWPRO_H
#define SWPRO_H

#include "adapter_includes.h"

// A Switch report is 64 bytes on the wire: the report ID, which TinyUSB adds,
// and these 63 bytes. This used to be 64 on the RP2040, where an older TinyUSB
// trimmed it to fit. Newer TinyUSB refuses a report that doesn't fit, and then
// nothing at all is sent in Switch mode.
#define SWPRO_HID_REPORT_LEN 63

extern const tusb_desc_device_t swpro_device_descriptor;
extern const uint8_t swpro_hid_report_descriptor[];
extern const uint8_t swpro_configuration_descriptor[];

bool swpro_usb_ready(void);
void swpro_hid_idle(void);
void swpro_hid_report(joybus_input_s *joybus_data);

#endif
