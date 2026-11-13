#include "xinput.h"

uint8_t _xinput_usb_ready_flags = 0b0000;
uint8_t _xinput_usb_ready = false;

// The adapter centres every stick on 128 when the controller is plugged in,
// so 128 is what must come out as zero
short sign_axis(uint8_t input_axis)
{

    float start = (float)(input_axis)-128;
    start *= 1.28;
    if ((start * 256) > 32765)
    {
        start = 32765;
    }
    else if ((start * 256) < -32765)
    {
        start = -32765;
    }
    else
    {
        start *= 256;
    }
    return (short)start;
}

bool xinput_usb_ready()
{
    return _xinput_usb_ready;
}

// A GameCube trigger at rest sits a count or more above the zero the
// controller reported for itself when it was plugged in, and nothing after
// this takes that out: XInput passes the number straight to the game. Below
// the dead zone is zero, and the rest of the travel is stretched to start
// from there.
#define XINPUT_TRIGGER_DEADZONE 8

static uint8_t _xinput_trigger(uint8_t value)
{
    if (value <= XINPUT_TRIGGER_DEADZONE) return 0;

    return (uint8_t) (((uint32_t) (value - XINPUT_TRIGGER_DEADZONE) * 255) / (255 - XINPUT_TRIGGER_DEADZONE));
}

// One GameCube controller as an Xbox 360 input report
static void _xinput_fill(xid_input_s *data, const joybus_input_s *joybus_data)
{
    data->stick_left_x  = sign_axis((joybus_data->stick_left_x));
    data->stick_left_y  = sign_axis((joybus_data->stick_left_y));
    data->stick_right_x = sign_axis((joybus_data->stick_right_x));
    data->stick_right_y = sign_axis((joybus_data->stick_right_y));

    data->dpad_up       = joybus_data->dpad_up;
    data->dpad_down     = joybus_data->dpad_down;
    data->dpad_left     = joybus_data->dpad_left;
    data->dpad_right    = joybus_data->dpad_right;

    data->button_menu   = joybus_data->button_start;
    data->bumper_r      = joybus_data->button_z;

    data->button_a = joybus_data->button_a;
    data->button_b = joybus_data->button_b;
    data->button_x = joybus_data->button_x;
    data->button_y = joybus_data->button_y;

    data->analog_trigger_l = (joybus_data->button_l) ? 255 : _xinput_trigger(joybus_data->analog_trigger_l);
    data->analog_trigger_r = (joybus_data->button_r) ? 255 : _xinput_trigger(joybus_data->analog_trigger_r);
}

#if XINPUT_RECEIVER

// XInput mode on an adapter with more than one port: an Xbox 360 wireless
// receiver.
//
// A wired Xbox 360 controller is one controller per USB device. Four of them
// side by side in one device only work for games that use the old XInput
// calls directly; Steam and Windows' newer GameInput take the first and
// ignore the rest. The wireless receiver is the one standard USB device that
// carries four controllers, and every host knows it. Each controller has its
// own interface, and the receiver says when a controller arrives or leaves,
// so an empty port is simply "no controller" instead of an idle one.
//
// What goes to the host, per controller, on that controller's IN endpoint:
//   08 80 / 08 00            a controller is there / is gone (2 bytes)
//   00 0F 00 F0 F0 CC ...    who the controller is, sent after it arrives
//   00 00 00 13 xx           battery
//   00 05 00 F0 00 12 ...    what the controller can do, when asked
//   00 01 00 F0 00 13 ...    input, in the wired report layout from byte 4
// What comes from the host, on the OUT endpoint:
//   08 00 0F C0              who is there?
//   00 00 02 80              what can the controller do?
//   00 01 0F C0 00 big small rumble
//   00 00 08 4x              player light (nothing to do)
//   00 00 00 40              sent by Windows after a controller arrives; it
//                            carries on without an answer
//
// All but the first are 29 bytes long.

#define XRX_PACKET_LEN 29

// Waiting to be sent for one controller, most urgent first
#define XRX_SEND_PRESENCE 0x01
#define XRX_SEND_LINK     0x02
#define XRX_SEND_BATTERY  0x04
#define XRX_SEND_CAPS     0x08

// "Full" as a wireless controller reports it. There is no battery here.
#define XRX_BATTERY_FULL 0xE7

// If the host stops collecting one controller's reports, the others carry on
// after this long instead of waiting for it
#define XRX_STALL_US 4000

typedef struct
{
    volatile uint8_t pending;   // XRX_SEND_ bits
    bool attached;              // A controller is on this slot
    bool streaming;             // The host has been told, so input is being sent
} xrx_slot_s;

static xrx_slot_s _xrx[4] = {0};

// The USB connection started over: tell the host about every slot again
void xinput_usb_reset(void)
{
    for (uint8_t slot = 0; slot < 4; slot++)
    {
        _xrx[slot].attached = false;
        _xrx[slot].streaming = false;
        _xrx[slot].pending = XRX_SEND_PRESENCE;
    }
}

void xinput_host_packet(uint8_t instance, const uint8_t *data, uint16_t len)
{
    if ((instance >= 4) || (len < 4)) return;

    if ((data[0] == 0x00) && (data[1] == 0x01) && (data[2] == 0x0F) && (data[3] == 0xC0))
    {
        // Rumble: the big and the small motor
        if (len >= 7) joybus_itf_enable_rumble(instance, (data[5] > 0) || (data[6] > 0));
    }
    else if ((data[0] == 0x08) && (data[1] == 0x00) && (data[2] == 0x0F) && (data[3] == 0xC0))
    {
        // Who is there?
        _xrx[instance].pending |= XRX_SEND_PRESENCE;
    }
    else if ((data[0] == 0x00) && (data[1] == 0x00) && (data[2] == 0x02) && (data[3] == 0x80))
    {
        // What can the controller do?
        _xrx[instance].pending |= XRX_SEND_CAPS;
    }
}

void xinput_hid_idle()
{
    static bool waiting = false;
    static uint32_t waiting_since = 0;

    if (_xinput_usb_ready) return;

    // Reports go out together, once the host has collected the last one from
    // every controller it is being sent
    bool ready = true;
    for (uint8_t slot = 0; slot < 4; slot++)
    {
        if (_xrx[slot].streaming && !tud_xinput_n_ready(slot)) ready = false;
    }

    if (ready)
    {
        waiting = false;
    }
    else
    {
        const uint32_t now = adapter_ll_get_timestamp_us();

        if (!waiting)
        {
            waiting = true;
            waiting_since = now;
        }
        else if ((uint32_t) (now - waiting_since) > XRX_STALL_US)
        {
            ready = true;
        }
    }

    _xinput_usb_ready = ready;
}

static void _xrx_send_presence(uint8_t slot, bool attached)
{
    const uint8_t packet[2] = {0x08, attached ? 0x80 : 0x00};
    tud_xinput_n_report(slot, packet, sizeof(packet));
}

static void _xrx_send_link(uint8_t slot)
{
    uint8_t packet[XRX_PACKET_LEN] = {
        0x00, 0x0F, 0x00, 0xF0, 0xF0, 0xCC,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // Serial number, set below
        0x00, 0x05,
        0x13, XRX_BATTERY_FULL,
        0x20, 0x1D, 0x30, 0x03, 0x40, 0x01,
        0x50, 0x01,                                     // Kind of controller: gamepad
        0xFF, 0xFF, 0xFF};

    // Each slot keeps the address it uses in Switch mode as its serial number
    packet[6] = slot;
    memcpy(&packet[7], global_loaded_settings.switch_mac_address[slot], 6);
    packet[13] = slot;

    tud_xinput_n_report(slot, packet, sizeof(packet));
}

static void _xrx_send_battery(uint8_t slot)
{
    uint8_t packet[XRX_PACKET_LEN] = {0x00, 0x00, 0x00, 0x13, XRX_BATTERY_FULL};
    tud_xinput_n_report(slot, packet, sizeof(packet));
}

static void _xrx_send_caps(uint8_t slot)
{
    // Every button, full range on the triggers and sticks, both motors
    uint8_t packet[XRX_PACKET_LEN] = {
        0x00, 0x05, 0x00, 0xF0, 0x00, 0x12,
        0xFF, 0xF7,             // Buttons
        0xFF, 0xFF,             // Triggers
        0xC0, 0xFF, 0xC0, 0xFF, // Left stick
        0xC0, 0xFF, 0xC0, 0xFF, // Right stick
        0xFF, 0xFF,             // Motors
        0x00};
    tud_xinput_n_report(slot, packet, sizeof(packet));
}

void xinput_hid_report(joybus_input_s *joybus_data)
{
    static xid_input_s data[4] = {0};

    for (uint8_t slot = 0; slot < 4; slot++)
    {
        xrx_slot_s *s = &_xrx[slot];
        const joybus_input_s *pad = NULL;

        for (uint i = 0; i < ADAPTER_PORT_COUNT; i++)
        {
            if (joybus_data[i].port_itf == slot) pad = &joybus_data[i];
        }

        // Plugged in or unplugged since the last pass
        if ((pad != NULL) != s->attached)
        {
            s->attached = (pad != NULL);
            s->pending = XRX_SEND_PRESENCE;
            if (!s->attached) s->streaming = false;
        }

        // One packet per controller per pass, and only once the host has
        // taken the one before
        if (!tud_xinput_n_ready(slot)) continue;

        if (s->pending & XRX_SEND_PRESENCE)
        {
            s->pending &= (uint8_t) ~XRX_SEND_PRESENCE;
            _xrx_send_presence(slot, s->attached);

            // A controller introduces itself after it arrives
            if (s->attached) s->pending |= (XRX_SEND_LINK | XRX_SEND_BATTERY);
            s->streaming = s->attached;
            continue;
        }

        if (!s->attached)
        {
            s->pending = 0;
            continue;
        }

        if (s->pending & XRX_SEND_LINK)
        {
            s->pending &= (uint8_t) ~XRX_SEND_LINK;
            _xrx_send_link(slot);
        }
        else if (s->pending & XRX_SEND_BATTERY)
        {
            s->pending &= (uint8_t) ~XRX_SEND_BATTERY;
            _xrx_send_battery(slot);
        }
        else if (s->pending & XRX_SEND_CAPS)
        {
            s->pending &= (uint8_t) ~XRX_SEND_CAPS;
            _xrx_send_caps(slot);
        }
        else
        {
            uint8_t packet[XRX_PACKET_LEN] = {0x00, 0x01, 0x00, 0xF0};

            // From here on it is the wired report: 00, its length, then the
            // buttons, triggers and sticks
            _xinput_fill(&data[slot], pad);
            data[slot].report_id = 0x00;
            data[slot].report_size = 0x13;
            memcpy(&packet[4], &data[slot], 14);

            tud_xinput_n_report(slot, packet, sizeof(packet));
        }
    }

    _xinput_usb_ready = false;
}

#else

// XInput mode on a one-port adapter: a wired Xbox 360 controller

void xinput_usb_reset(void)
{
}

void xinput_host_packet(uint8_t instance, const uint8_t *data, uint16_t len)
{
    // Rumble: 00 08 00 big small
    if ((len >= 5) && (data[0] == 0x00) && (data[1] == 0x08))
    {
        joybus_itf_enable_rumble(instance, (data[3] > 0) || (data[4] > 0));
    }
}

void xinput_hid_idle()
{
    if(_xinput_usb_ready) return;

    if(!(_xinput_usb_ready_flags&0b1000))
        _xinput_usb_ready_flags |= tud_xinput_n_ready(0) << 3;

    _xinput_usb_ready_flags |= 0b0111;

    _xinput_usb_ready = (_xinput_usb_ready_flags==0b1111) ? true : false;
}

void xinput_hid_report(joybus_input_s *joybus_data)
{
    static xid_input_s data[ADAPTER_PORT_COUNT] = {0};

    for (uint i = 0; i < ADAPTER_PORT_COUNT; i++)
    {
        if(joybus_data[i].port_itf<0) continue;

        uint8_t itf = (uint8_t) joybus_data[i].port_itf;

        _xinput_fill(&data[itf], &joybus_data[i]);

        tud_xinput_n_report(itf, &data[itf], XID_REPORT_LEN);
    }

    _xinput_usb_ready = false;
    _xinput_usb_ready_flags = 0;
}

#endif
