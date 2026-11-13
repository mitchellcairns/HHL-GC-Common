#ifndef XINPUT_H
#define XINPUT_H

#include "adapter_includes.h"

#define XID_REPORT_LEN 20

// An adapter with more than one port is an Xbox 360 wireless receiver in
// XInput mode, the standard USB device that carries several controllers.
// A one-port adapter is a wired Xbox 360 controller. See devices/xinput.c.
#define XINPUT_RECEIVER (ADAPTER_PORT_COUNT > 1)

typedef struct
{
    uint8_t report_id;
	uint8_t report_size;
	union
    {
        struct
        {
            uint8_t dpad_up     : 1;
            uint8_t dpad_down   : 1;
            uint8_t dpad_left      : 1;
            uint8_t dpad_right      : 1;
            uint8_t button_menu     : 1;
            uint8_t button_back     : 1;
            uint8_t button_stick_l  : 1;
            uint8_t button_stick_r  : 1;
        };
        uint8_t buttons_1 : 8;
    };
	union
    {
        struct
        {
            uint8_t bumper_l    : 1;
            uint8_t bumper_r    : 1;
            uint8_t button_guide: 1;
            uint8_t blank_1     : 1;
            uint8_t button_a    : 1;
            uint8_t button_b    : 1;
            uint8_t button_x    : 1;
            uint8_t button_y    : 1;
        };
        uint8_t buttons_2 : 8;
    };
	uint8_t analog_trigger_l;
	uint8_t analog_trigger_r;
	short stick_left_x;
	short stick_left_y;
	short stick_right_x;
	short stick_right_y;
	uint8_t reserved_1[6];
} __attribute__ ((packed)) xid_input_s;

bool xinput_usb_ready(void);
void xinput_hid_idle(void);
void xinput_hid_report(joybus_input_s *joybus_data);
void xinput_host_packet(uint8_t instance, const uint8_t *data, uint16_t len);
void xinput_usb_reset(void);

#endif
