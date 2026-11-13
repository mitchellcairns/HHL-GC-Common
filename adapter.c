#include "adapter.h"

input_mode_t _adapter_input_mode = INPUT_MODE_SWPRO;
joybus_input_s *_adapter_joybus_inputs = NULL;

typedef void (*usb_cb_t)(joybus_input_s *);
typedef void (*usb_idle_cb_t)(void);
typedef bool (*usb_ready_cb_t)(void);

usb_cb_t _usb_hid_cb = NULL;
usb_idle_cb_t _usb_idle_cb = NULL;
usb_ready_cb_t _usb_ready_cb = NULL;

#define FRAMES_OVERFLOW 24
uint8_t     _adapter_frames     = 0;
uint32_t    _adapter_rate       = USBRATE_8;

void adapter_set_interval(uint32_t rate)
{
    _adapter_rate = (uint32_t) rate;
    switch(rate)
    {
        case USBRATE_1:
        _adapter_frames = 1;
        break;
        case USBRATE_4:
        _adapter_frames = 4;
        break;
        case USBRATE_8:
        _adapter_frames = 8;
        break;
    }
}

// The mode one step forwards or backwards from the given one
static input_mode_t _adapter_next_mode(input_mode_t mode, bool forwards)
{
    if (forwards)
    {
        return (mode + 1 >= INPUT_MODE_MAX) ? 0 : (mode + 1);
    }

    return (!mode) ? (INPUT_MODE_MAX - 1) : (mode - 1);
}

// Turns a stored mode value into a mode this firmware has
static input_mode_t _adapter_valid_mode(uint32_t mode)
{
    if (mode == INPUT_MODE_LEGACY_SLIPPI) return INPUT_MODE_GCADAPTER;
    if (mode >= INPUT_MODE_MAX) return INPUT_MODE_SWPRO;
    return (input_mode_t) mode;
}

// The LED color that stands for a mode
static uint32_t _adapter_mode_color(input_mode_t mode)
{
    switch (mode)
    {
        default:
        case INPUT_MODE_SWPRO:
            return COLOR_YELLOW.color;

        case INPUT_MODE_XINPUT:
            return COLOR_GREEN.color;

        case INPUT_MODE_GCADAPTER:
            return COLOR_PURPLE.color;
    }
}

// The color for the mode that is running now. GameCube mode is purple on a
// console and cyan once the host has turned out to be a computer.
static uint32_t _adapter_current_color()
{
    if ((_adapter_input_mode == INPUT_MODE_GCADAPTER) && adapter_usb_host_is_computer())
    {
        return COLOR_CYAN.color;
    }

    return _adapter_mode_color(_adapter_input_mode);
}

// Shows a color on every LED, except that a port with a controller stays white
static void _adapter_show_color(uint32_t color)
{
    for (uint8_t i = 0; i < ADAPTER_RGB_COUNT; i++)
    {
        bool controller = (i < ADAPTER_PORT_COUNT) && (_adapter_joybus_inputs != NULL) &&
                          (_adapter_joybus_inputs[i].port_itf > -1);

        rgb_set_single(controller ? COLOR_WHITE.color : color, i);
    }
    rgb_set_dirty();
}

void adapter_mode_cycle(bool forwards)
{
    _adapter_input_mode = _adapter_next_mode(_adapter_input_mode, forwards);

    adapter_reboot_memory_u _mem = {
        .adapter_mode = _adapter_input_mode,
        .reboot_reason = ADAPTER_REBOOT_REASON_MODECHANGE};

    adapter_ll_reboot_with_memory(&_mem);
}

// The mode buttons are checked every 16 ms. One button has to stay held for
// this many checks (about 1 second) before it counts, so that bumping a
// button can't change the mode.
#define MODE_HOLD_TICKS 63
// A button counts as let go once it reads released this many checks in a row
#define MODE_RELEASE_TICKS 2

// When the default mode is saved, the LEDs blink off twice to confirm it.
// Each off and each on lasts this many checks (about 150 ms).
#define SAVE_BLINK_TICKS 9

static uint8_t _save_blink_remaining = 0;

// Starts the blink that confirms a save
static void _adapter_save_blink_start()
{
    _save_blink_remaining = SAVE_BLINK_TICKS * 4; // off, on, off, on
}

// One check's worth of the blink
static void _adapter_save_blink_task()
{
    if(!_save_blink_remaining) return;

    if((_save_blink_remaining % SAVE_BLINK_TICKS) == 0)
    {
        const bool off = ((_save_blink_remaining / SAVE_BLINK_TICKS) % 2) == 0;
        rgb_set_instant(off ? 0x00 : _adapter_current_color());
    }

    _save_blink_remaining--;

    // Finished: put white back on any port that has a controller
    if(!_save_blink_remaining) _adapter_show_color(_adapter_current_color());
}

void adapter_mode_cycle_task(uint32_t timestamp)
{
    static interval_s _i_state = {.last_time = 0, .this_time = 0};

    if(interval_run(timestamp, 16000, &_i_state))
    {
        _adapter_save_blink_task();

        #if(ADAPTER_BUTTON_2 > -1)
            static uint8_t hold_ticks = 0;      // Checks in a row with one button held
            static uint8_t release_ticks = 0;   // Checks in a row with nothing held
            static bool hold_forwards = false;  // Which button is being held
            static bool armed = false;          // Held long enough: change when let go
            static bool both_press = false;     // Both were pressed; wait for both to be let go
            static uint8_t both_ticks = 0;      // Checks with both buttons held
            static bool both_saved = false;     // This hold of both has already saved

            bool b1_read = !adapter_ll_gpio_read(ADAPTER_BUTTON_1);
            bool b2_read = !adapter_ll_gpio_read(ADAPTER_BUTTON_2);

            // Lockout loop. If any interface is greater than -1, do nothing.
            for(uint8_t i = 0; i < ADAPTER_PORT_COUNT; i++)
            {
                if(_adapter_joybus_inputs[i].port_itf>-1)
                {
                    // A controller was plugged in mid-hold: drop the hold
                    if(armed) _adapter_show_color(_adapter_current_color());
                    armed = false;
                    hold_ticks = 0;
                    release_ticks = 0;
                    both_press = false;
                    both_ticks = 0;
                    both_saved = false;
                    return;
                }
            }

            if(b1_read && b2_read)
            {
                // Both buttons: hold them for about a second to save the
                // current mode as the default. This also drops a
                // single-button hold.
                if(armed) _adapter_show_color(_adapter_current_color());
                armed = false;
                hold_ticks = 0;
                release_ticks = 0;
                both_press = true;

                if(!both_saved)
                {
                    both_ticks++;

                    if(both_ticks >= MODE_HOLD_TICKS)
                    {
                        // Save current mode as default. Saving does not
                        // restart the adapter, so it happens now, while the
                        // buttons are still down, and the LEDs blink to show
                        // it is done.
                        settings_set_mode(adapter_get_current_mode());
                        settings_save();
                        both_saved = true;
                        _adapter_save_blink_start();
                    }
                }
            }
            else if(both_press)
            {
                // Both were held. Nothing else happens until both are let go.
                if(!b1_read && !b2_read)
                {
                    both_press = false;
                    both_ticks = 0;
                    both_saved = false;
                }
            }
            else if(b1_read || b2_read)
            {
                // One button held. Button 2 steps forwards, button 1 backwards.
                bool forwards = b2_read;

                if(hold_ticks && (forwards != hold_forwards))
                {
                    // Moved to the other button: start counting again
                    if(armed) _adapter_show_color(_adapter_current_color());
                    armed = false;
                    hold_ticks = 0;
                }

                hold_forwards = forwards;
                release_ticks = 0;

                if(!armed)
                {
                    hold_ticks++;

                    if(hold_ticks >= MODE_HOLD_TICKS)
                    {
                        // Held long enough. Show the color of the mode this
                        // leads to, so the user can see it is time to let go.
                        armed = true;
                        _adapter_show_color(_adapter_mode_color(_adapter_next_mode(_adapter_input_mode, forwards)));
                    }
                }
            }
            else if(hold_ticks)
            {
                // Nothing is held any more
                release_ticks++;

                if(release_ticks >= MODE_RELEASE_TICKS)
                {
                    bool change = armed;

                    armed = false;
                    hold_ticks = 0;
                    release_ticks = 0;

                    // Changing mode restarts the adapter, and a button held
                    // during a restart starts update mode instead. So the
                    // change only happens here, after the button is let go.
                    if(change) adapter_mode_cycle(hold_forwards);
                }
            }
        #else
            static bool fwd_press = false;
            bool b1_read = !adapter_ll_gpio_read(ADAPTER_BUTTON_1);
            static bool _timer_reset = false;
            static bool _saved = false;

            // Lockout loop. If any interface is greater than -1, do nothing.
            for(uint8_t i = 0; i < ADAPTER_PORT_COUNT; i++)
            {
                if(_adapter_joybus_inputs[i].port_itf>-1) return;
            }

            if(b1_read && !fwd_press)
            {
                fwd_press = true;
                _timer_reset = true;
            }
            else if(b1_read && fwd_press)
            {
                static interval_s save_check_state = {0};
                if(interval_resettable_run(timestamp, 5000000, _timer_reset, &save_check_state))
                {
                    // Save current mode as default
                    settings_set_mode(adapter_get_current_mode());
                    settings_save();
                    _saved = true;
                    _adapter_save_blink_start();
                }
                _timer_reset = false;
            }
            else if(!b1_read && fwd_press)
            {
                if(!_saved)
                {
                    adapter_mode_cycle(true);
                }
                fwd_press = false;
            }

        #endif
    }
}

input_mode_t adapter_get_current_mode()
{
    return _adapter_input_mode;
}

bool adapter_usb_start(input_mode_t mode)
{

    _adapter_input_mode = mode;

    switch (mode)
    {
    default:
        _usb_hid_cb = NULL;
        _usb_idle_cb = NULL;
        break;

    case INPUT_MODE_GCADAPTER:
        _usb_hid_cb = gcinput_hid_report;
        _usb_idle_cb = gcinput_hid_idle;
        _usb_ready_cb = gcinput_usb_ready;
        // Nintendo's rate, which a console expects. A computer gets 1 ms
        // once it has been recognised (see _adapter_host_task).
        adapter_set_interval(USBRATE_8);
        break;

    case INPUT_MODE_SWPRO:
        _usb_hid_cb = swpro_hid_report;
        _usb_idle_cb = swpro_hid_idle;
        _usb_ready_cb = swpro_usb_ready;
        adapter_set_interval(USBRATE_8);
        break;

    case INPUT_MODE_XINPUT:
        _usb_hid_cb = xinput_hid_report;
        _usb_idle_cb = xinput_hid_idle;
        _usb_ready_cb = xinput_usb_ready;
        adapter_set_interval(USBRATE_1);
        break;
    }

    return tusb_init();
}

void adapter_usb_report(joybus_input_s *input)
{
  if(!_usb_hid_cb) return;

  _usb_hid_cb(input);
}

void adapter_usb_idle()
{
  if(!_usb_idle_cb) return;

  _usb_idle_cb();
}

bool adapter_usb_ready()
{
    if(!_usb_ready_cb) return false;

    return _usb_ready_cb();
}

void adapter_port_status_led(uint32_t timestamp, joybus_input_s *input)
{
    static interval_s _i_state = {.last_time = 0, .this_time = 0};
    static bool _port_plug[4] = {0,0,0,0};

    if(interval_run(timestamp, 100000, &_i_state))
    {
        for(uint8_t i = 0; i<ADAPTER_PORT_COUNT; i++)
        {
            if(_port_plug[i] != (input[i].port_itf > -1))
            {
                _port_plug[i] = (input[i].port_itf > -1);

                if(_port_plug[i])
                {
                    rgb_set_single(COLOR_WHITE.color, i);
                }
                else
                {
                    rgb_set_single(COLOR_RED.color, i);
                }
                rgb_set_dirty();
            }
        }
    }
}

// A controller plugged in after the adapter, on a computer.
//
// Steam, and anything else on a computer that uses SDL, asks each controller
// interface who is there once, when the adapter appears, and writes off the
// ones that don't answer. A port with no controller can't answer, so a
// controller plugged in afterwards was never noticed. A console keeps asking,
// so it never had the problem.
//
// When a controller arrives on an interface the computer has given up on, the
// adapter leaves the USB bus for a moment and comes back, and the computer
// asks every interface again. Controllers that were already working drop out
// for that moment. Consoles are left alone.

// An interface counts as empty after this many polls without a controller.
// That keeps out the moment after power-up, before a controller that is
// already plugged in has been recognised.
#define REPLUG_EMPTY_POLLS 100

// Time off the bus, long enough for the computer to notice
#define REPLUG_OFF_US 300000

static bool _replug_wanted = false;

// Runs after every poll of the controllers in Switch mode
static void _adapter_switch_plug_check()
{
    static uint8_t empty_polls[4] = {0};
    uint8_t attached = 0;   // One bit per interface with a controller
    uint8_t empty = 0;      // One bit per interface that has been empty a while

    for(uint8_t i = 0; i < ADAPTER_PORT_COUNT; i++)
    {
        const int itf = _adapter_joybus_inputs[i].port_itf;
        if((itf >= 0) && (itf < 4)) attached |= (uint8_t) (1 << itf);
    }

    for(uint8_t itf = 0; itf < 4; itf++)
    {
        if(attached & (1 << itf)) empty_polls[itf] = 0;
        else if(empty_polls[itf] < REPLUG_EMPTY_POLLS) empty_polls[itf]++;

        if(empty_polls[itf] >= REPLUG_EMPTY_POLLS) empty |= (uint8_t) (1 << itf);
    }

    switch_commands_set_empty(empty);

    // A controller is now on an interface whose handshake went unanswered
    if((switch_commands_missed() & attached) && adapter_usb_host_is_computer())
    {
        _replug_wanted = true;
    }
}

static void _adapter_replug_task(uint32_t timestamp)
{
    #if (ADAPTER_MCU_TYPE == MCU_TYPE_ESP32)
    (void) timestamp;

    if(!_replug_wanted) return;

    // The ESP32 already restarts whenever the bus goes quiet (tud_suspend_cb),
    // so it restarts here too, in the same mode. Its one controller is the one
    // that was just plugged in, so nobody else is interrupted.
    adapter_reboot_memory_u _mem = {
        .adapter_mode = _adapter_input_mode,
        .reboot_reason = ADAPTER_REBOOT_REASON_MODECHANGE};

    adapter_ll_reboot_with_memory(&_mem);
    #else
    static bool off = false;
    static uint32_t off_since = 0;

    if(off)
    {
        if((uint32_t) (timestamp - off_since) < REPLUG_OFF_US) return;

        off = false;
        _replug_wanted = false;
        switch_commands_clear_missed();
        tud_connect();
        return;
    }

    if(!_replug_wanted) return;

    _replug_wanted = false;
    switch_commands_clear_missed();
    tud_disconnect();
    off = true;
    off_since = timestamp;
    #endif
}

// Report pacing for Switch mode, the same as HOJA's.
//
// Reports go out on a fixed pattern of USB frames: 8, 8, then 9 frames apart.
// That is three reports every 25 ms, exactly two for each frame of a 60 fps
// game, and it follows the console's own frame clock instead of a timer on
// this side. The controllers are read on the frame that sends, so a report
// carries input read just before it.
static void _adapter_comms_switch(uint32_t sof_elapsed)
{
    static uint8_t frame_counter = 0;   // USB frames since a report last came due
    static uint8_t sequence_step = 0;   // Place in the 8, 8, 9 pattern
    static bool    send_due = false;    // A report is due and waiting for the endpoints
    static bool    init = false;

    if(!init)
    {
        joybus_itf_poll(&_adapter_joybus_inputs);
        init = true;
        return;
    }

    // Normally one frame has gone by since the last pass. Catch up if the loop
    // was held up, but don't spin on a jump in the frame number (a bus reset,
    // or the host waking up).
    if(sof_elapsed > 16) sof_elapsed = 16;

    for(uint32_t i = 0; i < sof_elapsed; i++)
    {
        const uint8_t threshold = (sequence_step == 2) ? 8 : 7;

        frame_counter++;

        if(frame_counter > threshold)
        {
            frame_counter = 0;
            sequence_step = (sequence_step + 1) % 3;
            send_due = true;
        }
    }

    // The controllers are still polled on every frame, which keeps plugging in,
    // unplugging and rumble as quick as they were. On a frame that sends, this
    // is the read the report uses.
    if(sof_elapsed)
    {
        joybus_itf_poll(&_adapter_joybus_inputs);
        _adapter_switch_plug_check();
    }

    // The pattern above runs on regardless. If the host has not collected the
    // last report yet, this one goes as soon as it has.
    if(send_due && adapter_usb_ready())
    {
        send_due = false;
        adapter_usb_report(_adapter_joybus_inputs);
    }
}

bool _adapter_ready = false;
void adapter_comms_task(uint32_t timestamp)
{

    //if(!_adapter_ready)
    //{
    //    _adapter_ready = adapter_usb_ready();
    //    adapter_usb_idle();
    //    tud_task();
    //    return;
    //}

    static interval_s adapter_interval = {0};

    static uint32_t _total_frames_passed = 0;
    static bool     _timer_state_met    = false;
    static bool     _frame_state_met    = false;
    static bool     sof_caught = false;

    uint32_t sof_elapsed = adapter_ll_usb_get_sof_elapsed();

    if(_adapter_input_mode == INPUT_MODE_SWPRO)
    {
        _adapter_comms_switch(sof_elapsed);
        _adapter_replug_task(timestamp);

        #if(ADAPTER_MCU_TYPE==MCU_TYPE_RP2040)
        tud_task();
        #endif

        adapter_usb_idle();
        adapter_port_status_led(timestamp, _adapter_joybus_inputs);
        return;
    }

    sof_caught |= (sof_elapsed>0) ? true : false;

    if(!_timer_state_met)
    {
        if(_adapter_rate == USBRATE_1) 
            _timer_state_met = true;
        else if(interval_run(timestamp, _adapter_rate, &adapter_interval))
            _timer_state_met = true;
    }

    static bool init = false;
    if(!init)
    {
        sof_caught = false;
        joybus_itf_poll(&_adapter_joybus_inputs);
        init = true;
    }
    else if(sof_caught)
    {   
        sof_caught = false;
        
        if(_total_frames_passed < _adapter_frames)
            joybus_itf_poll(&_adapter_joybus_inputs);
        else if(_total_frames_passed >= FRAMES_OVERFLOW)
        {
            _total_frames_passed = 0;
            joybus_itf_poll(&_adapter_joybus_inputs);
        }
        
        _total_frames_passed += 1;

        if(_total_frames_passed >= _adapter_frames)
        {
            _frame_state_met = true;
        }
    }

    if(_timer_state_met && adapter_usb_ready() && _frame_state_met)
    {
        _total_frames_passed = 0;
        _timer_state_met    = false;
        _frame_state_met    = false;
        adapter_usb_report(_adapter_joybus_inputs);
    }

    #if(ADAPTER_MCU_TYPE==MCU_TYPE_RP2040)
    tud_task();
    #endif
    
    adapter_usb_idle();
    adapter_port_status_led(timestamp, _adapter_joybus_inputs);

}

void adapter_main_init()
{
    adapter_ll_hardware_setup();

    switch_analog_calibration_init();

    rgb_init();

    joybus_init();

    // Load boot reason if applicable
    adapter_reboot_memory_u _reboot_mem = {0};

    adapter_ll_get_reboot_memory(&_reboot_mem);


    input_mode_t mode = INPUT_MODE_SWPRO;

    if (settings_load())
    {

        if(!global_loaded_settings.adapter_hardware_test)
        {
            // Run HW test again
            if(!cb_adapter_hardware_test())
            {
                rgb_set_all(COLOR_ORANGE.color);
                // Halt
                for(;;) {}
            }
            // Otherwise run normally and save
            global_loaded_settings.adapter_hardware_test = true;
            settings_save();
        }

        if (_reboot_mem.reboot_reason == ADAPTER_REBOOT_REASON_MODECHANGE)
        {
            mode = _adapter_valid_mode(_reboot_mem.adapter_mode);
        }
        else
        {
            mode = _adapter_valid_mode(global_loaded_settings.input_mode);
        }

        rgb_set_all(_adapter_mode_color(mode));
    }
    else 
    {
        rgb_set_all(COLOR_ORANGE.color);
        // Halt
        for(;;) {}
    }

    rgb_set_dirty();

    if(!adapter_usb_start(mode))
    {
        rgb_set_all(COLOR_RED.color);
        rgb_set_dirty();
    }
    else
    {
        adapter_ll_usb_task_start();
    }
}

// GameCube mode is one mode for consoles and computers. It starts at Nintendo's
// 8 ms report rate, which a console expects. When the host turns out to be a
// computer it moves to 1 ms, the rate Slippi and Dolphin want, and the LEDs
// turn cyan to show it. The host is recognised from its first request, long
// before it starts reading reports.
static void _adapter_host_task()
{
    static bool done = false;

    if (done || (_adapter_input_mode != INPUT_MODE_GCADAPTER)) return;
    if (!adapter_usb_host_is_computer()) return;

    done = true;
    adapter_set_interval(USBRATE_1);
    _adapter_show_color(COLOR_CYAN.color);
}

void adapter_main_loop()
{
    for(;;)
    {
        uint32_t _t = adapter_ll_get_timestamp_us();

        adapter_ll_save_check();

        rgb_task(_t);
        adapter_comms_task(_t);
        _adapter_host_task();
        adapter_mode_cycle_task(_t);
    }
}