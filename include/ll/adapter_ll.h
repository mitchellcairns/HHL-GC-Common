
#ifndef ADAPTER_LL_H
#define ADAPTER_LL_H

#include "adapter_includes.h"

uint16_t adapter_ll_get_usb_sof();
void adapter_ll_write_settings_to_memory(adapter_settings_s *input);
void adapter_ll_load_settings_from_memory(adapter_settings_s *output);
void adapter_ll_save_check();
uint8_t adapter_ll_generate_random_8();
void adapter_ll_reboot_bootloader();
void adapter_ll_reboot_with_memory(adapter_reboot_memory_u *msg);
void adapter_ll_get_reboot_memory(adapter_reboot_memory_u *msg);
bool adapter_ll_gpio_read(uint32_t gpio);
void adapter_ll_hardware_setup();
uint32_t adapter_ll_get_timestamp_us();
void adapter_ll_usb_task_start();
void adapter_ll_usb_set_clear(int8_t itf, joybus_input_s *_adapter_joybus_inputs);
void adapter_ll_usb_unset_clear(joybus_input_s *_adapter_joybus_inputs);
bool adapter_ll_usb_get_clear();

#endif