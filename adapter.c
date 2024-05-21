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

void adapter_mode_cycle(bool forwards)
{
    if (forwards)
    {
        if (_adapter_input_mode + 1 >= INPUT_MODE_MAX)
            _adapter_input_mode = 0;
        else
            _adapter_input_mode += 1;
    }
    else
    {
        if (!_adapter_input_mode)
            _adapter_input_mode = (INPUT_MODE_MAX - 1);
        else
            _adapter_input_mode -= 1;
    }

    adapter_reboot_memory_u _mem = {
        .adapter_mode = _adapter_input_mode,
        .reboot_reason = ADAPTER_REBOOT_REASON_MODECHANGE};

    adapter_ll_reboot_with_memory(&_mem);
}

void adapter_mode_cycle_task(uint32_t timestamp)
{
    static interval_s _i_state = {.last_time = 0, .this_time = 0};
    static bool fwd_press = false;
    static bool back_press = false;
    static bool both_press = false;

    if(interval_run(timestamp, 16000, &_i_state))
    {
        #if(ADAPTER_BUTTON_2 > -1)
            bool b1_read = !adapter_ll_gpio_read(ADAPTER_BUTTON_1);
            bool b2_read = !adapter_ll_gpio_read(ADAPTER_BUTTON_2);

            // Lockout loop. If any interface is greater than -1, do nothing.
            for(uint8_t i = 0; i < ADAPTER_PORT_COUNT; i++)
            {
                if(_adapter_joybus_inputs[i].port_itf>-1) return;
            }

            if(b1_read && !back_press && !both_press)
            {
                back_press = true;
            }
            else if(!b1_read && back_press)
            {
                back_press = false;
                adapter_mode_cycle(false);
            }

            if(b2_read && !fwd_press && !both_press)
            {
                fwd_press = true;
            }
            else if (!b2_read && fwd_press)
            {
                fwd_press = false;
                adapter_mode_cycle(true);
            }

            if(b1_read && b2_read && !both_press)
            {
                fwd_press = false;
                back_press = false;
                both_press = true;
            }
            else if (!b1_read && !b2_read && both_press)
            {
                // Save current mode as default
                settings_set_mode(adapter_get_current_mode());
                settings_save();
                both_press = false;
            }
        #else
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
        adapter_set_interval(USBRATE_8);
        break;

    case INPUT_MODE_SLIPPI:
        _usb_hid_cb = gcinput_hid_report;
        _usb_idle_cb = gcinput_hid_idle;
        _usb_ready_cb = gcinput_usb_ready;
        adapter_set_interval(USBRATE_1);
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
            mode = _reboot_mem.adapter_mode;
        }
        else
        {
            mode = global_loaded_settings.input_mode;
        }

        switch (mode)
        {
            default:
            case INPUT_MODE_SWPRO:
                rgb_set_all(COLOR_YELLOW.color);
                break;

            case INPUT_MODE_SLIPPI:
                rgb_set_all(COLOR_CYAN.color);
                break;

            case INPUT_MODE_XINPUT:
                rgb_set_all(COLOR_GREEN.color);
                break;

            case INPUT_MODE_GCADAPTER:
                rgb_set_all(COLOR_PURPLE.color);
                break;
        }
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

void adapter_main_loop()
{
    for(;;)
    {
        uint32_t _t = adapter_ll_get_timestamp_us();

        adapter_ll_save_check();

        rgb_task(_t);
        adapter_comms_task(_t);
        adapter_mode_cycle_task(_t);
    }
}