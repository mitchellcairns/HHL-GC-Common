#include "switch_commands.h"

// This C file handles various Switch gamepad commands (OUT reports)

// OUT reports from the host wait here until the interface's next input report
// slot. This is a queue rather than a single slot so that commands arriving
// close together don't overwrite each other (as NS-LIB-HID does).
//
// One side writes (the USB callback) and the other reads (the report loop),
// possibly on different cores, so each side only ever changes its own index.
#define SW_CMD_FIFO_DEPTH 8 // Must be a power of two

typedef struct
{
  uint8_t report_id;
  uint16_t len;
  uint8_t data[SW_REPORT_SIZE];
} sw_pending_s;

static sw_pending_s _switch_fifo[4][SW_CMD_FIFO_DEPTH];
static volatile uint8_t _switch_fifo_head[4] = {0}; // Next entry to read
static volatile uint8_t _switch_fifo_tail[4] = {0}; // Next entry to write

// An interface with no controller is not serviced. If it has been left alone
// for this long, only the newest command it was sent is still worth answering.
#define SW_CMD_IDLE_US 100000
static uint32_t _switch_last_process_us[4] = {0};

// One bit per interface. "Empty" is set from the main loop for interfaces that
// have had no controller for a while. "Missed" is set here when the host tries
// to start up one of those: nothing can answer it. See adapter.c for what is
// done about it.
static volatile uint8_t _switch_empty_mask = 0;
static volatile uint8_t _switch_missed_mask = 0;

uint8_t _switch_reporting_mode[4] = {0x3F,0x3F,0x3F,0x3F};

uint8_t _switch_command_buffer[4][64] = {0};
uint8_t _switch_command_report_id[4] = {0};
//uint8_t _switch_mac_address[6] = {0};
uint8_t _switch_ltk[16] = {0};

void generate_ltk()
{
  printf("Generated LTK: ");
  for(uint8_t i = 0; i < 16; i++)
  {
    _switch_ltk[i] = adapter_ll_generate_random_8();
    printf("%X : ", _switch_ltk[i]);
  }
  printf("\n");
}

void clear_report(uint8_t itf)
{
  memset(_switch_command_buffer[itf], 0, 64*sizeof(uint8_t));
}

void set_report_id(uint8_t itf, uint8_t report_id)
{
  _switch_command_report_id[itf] = report_id;
}

void set_ack(uint8_t itf, uint8_t ack)
{
  _switch_command_buffer[itf][12] = ack;
}

void set_command(uint8_t itf, uint8_t command)
{
  _switch_command_buffer[itf][13] = command;
}

void set_timer(uint8_t itf)
{
  static int16_t _switch_timer = 0;
  _switch_command_buffer[itf][0] = (uint8_t) _switch_timer;
  //printf("Td=%d \n", _switch_timer);
  _switch_timer+=3;
  if (_switch_timer > 0xFF)
  {
    _switch_timer -= 0xFF;
  }
}

void set_battconn(uint8_t itf)
{
  // Battery full, not charging, powered over USB. This is what NS-LIB-HID
  // reports for a wired device with no battery. Bits 5-7 are the battery level
  // (4 = full) and bit 0 is external power. The old value, 0x01, read as an
  // empty battery.
  _switch_command_buffer[itf][1] = 0x81;
}

// Buttons and sticks, as they sit in both the 0x30 input report and the 0x21
// command reply. Each stick is two 12-bit values packed into three bytes.
void set_inputdata(uint8_t itf, const sw_input_s *input_data)
{
  _switch_command_buffer[itf][2] = input_data->right_buttons;
  _switch_command_buffer[itf][3] = input_data->shared_buttons;
  _switch_command_buffer[itf][4] = input_data->left_buttons;

  _switch_command_buffer[itf][5]   = (input_data->ls_x & 0xFF);
  _switch_command_buffer[itf][6]   = ((input_data->ls_x & 0xF00) >> 8) | ((input_data->ls_y & 0xF) << 4);
  _switch_command_buffer[itf][7]   = (input_data->ls_y & 0xFF0) >> 4;

  _switch_command_buffer[itf][8]   = (input_data->rs_x & 0xFF);
  _switch_command_buffer[itf][9]   = ((input_data->rs_x & 0xF00) >> 8) | ((input_data->rs_y & 0xF) << 4);
  _switch_command_buffer[itf][10]  = (input_data->rs_y & 0xFF0) >> 4;
}

void set_devinfo(uint8_t itf)
{
  // Controller firmware 4.33, the same as NS-LIB-HID reports. This was held at
  // 3.72 over a gyro concern, which does not apply here: a GameCube controller
  // has no motion to report.
  _switch_command_buffer[itf][14] = 0x04; // NS Firmware primary   (4.x)
  _switch_command_buffer[itf][15] = 0x33; // NS Firmware secondary (x.33)

  // Procon   - 0x03, 0x02
  // N64      - 0x0C, 0x11
  // SNES     - 0x0B, 0x02
  // Famicom  - 0x07, 0x02
  // NES      - 0x09, 0x02
  // Genesis  - 0x0D, 0x02
  _switch_command_buffer[itf][16] = 0x03; // Controller ID primary (Pro Controller)
  _switch_command_buffer[itf][17] = 0x02; // Controller ID secondary

  // This interface's MAC address. Here it goes most significant byte first,
  // the reverse of the 0x81 info reply and the pairing reply, which send the
  // stored bytes in order. It used to be left as zeros for every controller.
  for(uint8_t i = 0; i < 6; i++)
  {
    _switch_command_buffer[itf][18+i] = global_loaded_settings.switch_mac_address[itf][5-i];
  }

  _switch_command_buffer[itf][24] = 0x01;
  _switch_command_buffer[itf][25] = 0x02; // It's 2 now? Ok.
}

void set_sub_triggertime(uint8_t itf, uint16_t time_10_ms)
{
  uint8_t upper_ms = 0xFF & time_10_ms;
  uint8_t lower_ms = (0xFF00 & time_10_ms) >> 8;

  // Set all button groups
  // L - 15, 16
  // R - 17, 18
  // ZL - 19, 20
  // ZR - 21, 22
  // SL - 23, 24
  // SR - 25, 26
  // Home - 27, 28

  for(uint8_t i = 0; i < 14; i+=2)
  {
      _switch_command_buffer[itf][14 + i] = upper_ms;
      _switch_command_buffer[itf][15 + i] = lower_ms;
  }
}

void set_shipmode(uint8_t ship_mode)
{
  // Unhandled.
}

/**
 * HD rumble
 *
 * The Switch sends rumble as a 32-bit word in one of several encodings. Some
 * give the amplitude outright, and others only say how it changes from the
 * word before ("add 4", "subtract 1", "set to 240"), with up to three steps
 * in one word. A GameCube motor is only on or off, so this follows the
 * amplitude of the high and low bands through every encoding, the same way
 * NS-LIB-HID decodes them, and reports whether any step of the word is above
 * silence. Frequency is not needed for that and is left out.
 *
 * The old check only understood the outright encoding, so rumble that a game
 * sent in the other encodings was lost or cut off.
 */

// What a 5-bit command does to an amplitude
#define SW_RUMBLE_IGNORE      0 // Leave it
#define SW_RUMBLE_DEFAULT     1 // Back to the default (silent)
#define SW_RUMBLE_SUBSTITUTE  2 // Replace it with the value
#define SW_RUMBLE_SUM         3 // Add the value, limited to 0..255

typedef struct
{
  uint8_t action;
  int16_t value;
} sw_rumble_cmd_s;

// The amplitude half of NS-LIB-HID's ns_lib_haptic_cmd_table
static const sw_rumble_cmd_s _switch_rumble_cmds[32] = {
  {SW_RUMBLE_DEFAULT, 0},
  {SW_RUMBLE_SUBSTITUTE, 0},   {SW_RUMBLE_SUBSTITUTE, 240}, {SW_RUMBLE_SUBSTITUTE, 224},
  {SW_RUMBLE_SUBSTITUTE, 208}, {SW_RUMBLE_SUBSTITUTE, 192}, {SW_RUMBLE_SUBSTITUTE, 176},
  {SW_RUMBLE_SUBSTITUTE, 160}, {SW_RUMBLE_SUBSTITUTE, 144}, {SW_RUMBLE_SUBSTITUTE, 128},
  {SW_RUMBLE_SUBSTITUTE, 112}, {SW_RUMBLE_SUBSTITUTE, 96},
  {SW_RUMBLE_IGNORE, 0}, {SW_RUMBLE_IGNORE, 0}, {SW_RUMBLE_IGNORE, 0}, {SW_RUMBLE_IGNORE, 0}, {SW_RUMBLE_IGNORE, 0},
  {SW_RUMBLE_SUM, 4},  {SW_RUMBLE_SUM, 4},  {SW_RUMBLE_SUM, 4},
  {SW_RUMBLE_SUM, 1},  {SW_RUMBLE_SUM, 1},  {SW_RUMBLE_SUM, 1},
  {SW_RUMBLE_IGNORE, 0}, {SW_RUMBLE_IGNORE, 0}, {SW_RUMBLE_IGNORE, 0},
  {SW_RUMBLE_SUM, -1}, {SW_RUMBLE_SUM, -1}, {SW_RUMBLE_SUM, -1},
  {SW_RUMBLE_SUM, -4}, {SW_RUMBLE_SUM, -4}, {SW_RUMBLE_SUM, -4},
};

// Amplitudes run from 0 to 255 on a logarithmic scale. 0 and 1 are silent.
#define SW_RUMBLE_AUDIBLE 2

typedef struct
{
  uint8_t hi_amp;     // High band amplitude after the last word
  uint8_t lo_amp;     // Low band amplitude after the last word
  uint32_t last_data; // The last word's 30 data bits; a repeat is not applied again
  bool on;            // Whether the last decoded word had anything audible in it
} sw_rumble_s;

// One per controller. Both bands start just at the edge of audible.
static sw_rumble_s _switch_rumble[4] = {
  {SW_RUMBLE_AUDIBLE, SW_RUMBLE_AUDIBLE, 0, false},
  {SW_RUMBLE_AUDIBLE, SW_RUMBLE_AUDIBLE, 0, false},
  {SW_RUMBLE_AUDIBLE, SW_RUMBLE_AUDIBLE, 0, false},
  {SW_RUMBLE_AUDIBLE, SW_RUMBLE_AUDIBLE, 0, false},
};

// Applies one 5-bit command to an amplitude
static uint8_t _switch_rumble_apply(uint8_t cmd, uint8_t current)
{
  const sw_rumble_cmd_s *c = &_switch_rumble_cmds[cmd & 31];
  int32_t result;

  switch(c->action)
  {
    case SW_RUMBLE_IGNORE:
      return current;

    case SW_RUMBLE_SUBSTITUTE:
      return (uint8_t) c->value;

    case SW_RUMBLE_SUM:
      result = (int32_t) current + c->value;
      if(result < 0) result = 0;
      if(result > 255) result = 255;
      return (uint8_t) result;

    default:
      return 0;
  }
}

// Turns the host's 7-bit amplitude code into the 0..255 scale. The code is in
// three sections with different step sizes.
static uint8_t _switch_rumble_amp(uint8_t code)
{
  code &= 127;

  if(code == 0) return 0;
  if(code < 16) return (uint8_t) (8 * code + 7);
  if(code < 32) return (uint8_t) (2 * code + 97);
  return (uint8_t) (code + 128);
}

// True when either band is above silence
static bool _switch_rumble_audible(const sw_rumble_s *s)
{
  return (s->hi_amp >= SW_RUMBLE_AUDIBLE) || (s->lo_amp >= SW_RUMBLE_AUDIBLE);
}

// Applies one pair of 5-bit commands (high band, low band)
static bool _switch_rumble_step(sw_rumble_s *s, uint8_t hi_cmd, uint8_t lo_cmd)
{
  s->hi_amp = _switch_rumble_apply(hi_cmd, s->hi_amp);
  s->lo_amp = _switch_rumble_apply(lo_cmd, s->lo_amp);
  return _switch_rumble_audible(s);
}

// Decodes one rumble word. Returns true if the motor should run.
static bool _switch_rumble_decode(sw_rumble_s *s, uint32_t word)
{
  const uint32_t data = word & 0x3FFFFFFF;
  const uint8_t format = (uint8_t) (word >> 30);
  bool on = false;

  // How many pairs of 5-bit commands the word holds, if it is that kind
  uint8_t five_bit_pairs = 0;

  switch(format)
  {
    // Stop
    case 0:
      s->hi_amp = 0;
      return false;

    case 1:
      if((data & 0xFFFFF) == 0)
      {
        five_bit_pairs = 1;
      }
      else if((data & 0x3) == 0)
      {
        // Both amplitudes given outright
        s->hi_amp = _switch_rumble_amp((uint8_t) (word >> 9));
        s->lo_amp = _switch_rumble_amp((uint8_t) (word >> 23));
        return _switch_rumble_audible(s);
      }
      else if((data & 0x2) == 0x2)
      {
        // One value given outright, then two pairs of commands. The value is
        // an amplitude or a frequency, for the high or the low band.
        const bool high_band = word & 0x1;
        const bool is_frequency = word & 0x4;

        if(!is_frequency)
        {
          if(high_band) s->hi_amp = _switch_rumble_amp((uint8_t) (word >> 23));
          else          s->lo_amp = _switch_rumble_amp((uint8_t) (word >> 23));
        }
        on |= _switch_rumble_audible(s);
        on |= _switch_rumble_step(s, (uint8_t) (word >> 13), (uint8_t) (word >> 18));
        on |= _switch_rumble_step(s, (uint8_t) (word >> 3),  (uint8_t) (word >> 8));
        return on;
      }
      else
      {
        // Not a known encoding: nothing changes
        return s->on;
      }
      break;

    case 2:
      if((data & 0x3FF) == 0)
      {
        five_bit_pairs = 2;
      }
      else
      {
        // One band's amplitude given outright with a command for the other
        // band, then one pair of commands
        const bool high_band = word & 0x1;
        const uint8_t amp = _switch_rumble_amp((uint8_t) (word >> 23));
        const uint8_t other_cmd = (uint8_t) (word >> 18);

        if(high_band)
        {
          s->hi_amp = amp;
          s->lo_amp = _switch_rumble_apply(other_cmd, s->lo_amp);
        }
        else
        {
          s->lo_amp = amp;
          s->hi_amp = _switch_rumble_apply(other_cmd, s->hi_amp);
        }
        on |= _switch_rumble_audible(s);
        on |= _switch_rumble_step(s, (uint8_t) (word >> 8), (uint8_t) (word >> 13));
        return on;
      }
      break;

    default:
    case 3:
      five_bit_pairs = 3;
      break;
  }

  // One, two or three pairs of 5-bit commands. The first pair sits in the
  // highest bits.
  for(uint8_t i = 0; i < five_bit_pairs; i++)
  {
    const uint8_t shift = (uint8_t) (20 - (10 * i));
    on |= _switch_rumble_step(s, (uint8_t) (word >> shift), (uint8_t) (word >> (shift + 5)));
  }

  return on;
}

// Translate and handle rumble. `data` points at the four bytes of one rumble
// word (the left motor's; a GameCube controller has one motor). Every word has
// to come through here once, in the order the host sent them.
void rumble_translate(uint8_t itf, const uint8_t *data)
{
  if(itf >= 4) return;

  sw_rumble_s *s = &_switch_rumble[itf];

  const uint32_t word = (uint32_t) data[0] | ((uint32_t) data[1] << 8) |
                        ((uint32_t) data[2] << 16) | ((uint32_t) data[3] << 24);

  // A repeat of the last word is not applied a second time
  if((word & 0x3FFFFFFF) != s->last_data)
  {
    s->last_data = word & 0x3FFFFFFF;
    s->on = _switch_rumble_decode(s, word);
  }

  joybus_itf_enable_rumble(itf, s->on);
}

// Sends mac address with 0x81 command (unknown?)
void info_set_mac(uint8_t itf)
{
  _switch_command_buffer[itf][0] = 0x01;
  _switch_command_buffer[itf][1] = 0x00;
  _switch_command_buffer[itf][2] = 0x03;
  for(uint i = 0; i<6; i++)
  {
    _switch_command_buffer[itf][3+i] = global_loaded_settings.switch_mac_address[itf][i];
  }
}

// A second part to the initialization,
// no idea what this does but it's needed
// to get continued comms over USB.
void info_set_init(uint8_t itf)
{
  _switch_command_buffer[itf][0] = 0x02;
}

// Returns true if a reply was sent
bool info_handler(uint8_t itf, uint8_t info_code)
{
  // 0x04 (use USB only) gets no reply from a real controller, and NS-LIB-HID
  // sends none either. Input reports just carry on.
  if(info_code == 0x04) return false;

  clear_report(itf);
  set_report_id(itf, 0x81);

  switch(info_code)
  {
    case 0x01:
      printf("MAC Address requested.");
      info_set_mac(itf);
      break;

    default:
      printf("Unknown setup requested: %X", info_code);
      _switch_command_buffer[itf][0] = info_code;
      break;
  }

  tud_hid_n_report(itf, _switch_command_report_id[itf], _switch_command_buffer[itf], SWPRO_HID_REPORT_LEN);
  return true;
}

void pairing_set(uint8_t itf, uint8_t phase)
{
  // Respond with MAC address and "Pro Controller".
  const uint8_t pro_controller_string[24] = {0x00, 0x25, 0x08, 0x50, 0x72, 0x6F, 0x20, 0x43, 0x6F,
                                      0x6E, 0x74, 0x72, 0x6F, 0x6C, 0x6C, 0x65, 0x72, 0x00,
                                      0x00, 0x00, 0x00, 0x00, 0x00, 0x68};
  switch(phase)
  {
    default:
    case 1:
      set_ack(itf, 0x81);
      _switch_command_buffer[itf][14] = 1;
      memcpy(&(_switch_command_buffer[itf][15]), &(global_loaded_settings.switch_mac_address[itf]), 6);
      memcpy(&_switch_command_buffer[itf][15+6], pro_controller_string, 24);
      break;
    case 2:
      set_ack(itf, 0x81);
      _switch_command_buffer[itf][14] = 2;
      memcpy(&_switch_command_buffer[itf][15], _switch_ltk, 16);
      break;
    case 3:
      set_ack(itf, 0x81);
      _switch_command_buffer[itf][14] = 3;
      break;
  }
}

// Handles a command, always 0x21 as a response ID
void command_handler(uint8_t itf, uint8_t command, const uint8_t *data, uint16_t len, const sw_input_s *input_data)
{
  // Clear report
  clear_report(itf);

  // Set report ID
  set_report_id(itf, 0x21);

  // Update timer
  set_timer(itf);

  // Set connection/power info
  set_battconn(itf);

  // A command reply carries the buttons and sticks too, and the host reads
  // them. Left as zeros they are a stick pushed fully down and left.
  set_inputdata(itf, input_data);

  // Set subcmd
  set_command(itf, command);
  printf("CMD: ");

  switch(command)
  {
    case SW_CMD_SET_NFC:
      printf("Set NFC MCU:\n");
      set_ack(itf, 0x80);
      break;

    case SW_CMD_ENABLE_IMU:
      printf("Enable IMU: %d\n", data[11]);

      set_ack(itf, 0x80);
      break;

    case SW_CMD_SET_PAIRING:
      printf("Set pairing.\n");
      pairing_set(itf, data[11]);
      break;

    case SW_CMD_SET_INPUTMODE:
      printf("Input mode change: %X\n", data[11]);
      set_ack(itf, 0x80);
      _switch_reporting_mode[itf] = data[11];
      break;

    case SW_CMD_GET_DEVICEINFO:
      printf("Get device info.\n");
      set_ack(itf, 0x82);
      set_devinfo(itf);
      break;

    case SW_CMD_SET_SHIPMODE:
      printf("Set ship mode: %X\n", data[11]);
      set_ack(itf, 0x80);
      break;

    case SW_CMD_GET_SPI:
      printf("Read SPI. Address: %X, %X | Len: %d\n", data[12], data[11], data[15]);
      set_ack(itf, 0x90);
      sw_spi_readfromaddress(itf, data[12], data[11], data[15]);
      break;

    case SW_CMD_SET_SPI:
      printf("Write SPI. Address: %X, %X | Len: %d\n", data[12], data[11], data[15]);
      set_ack(itf, 0x80);
      // Nothing is kept from a write, so there is nothing to save. (This used
      // to rewrite the settings in flash when the host wrote IMU calibration.)
      break;

    case SW_CMD_GET_TRIGGERET:
      printf("Get trigger ET.\n");
      set_ack(itf, 0x83);
      set_sub_triggertime(itf, 100);
      break;

    case SW_CMD_ENABLE_VIBRATE:
      printf("Enable vibration.\n");
      set_ack(itf, 0x80);
      break;

    case SW_CMD_SET_PLAYER:
      printf("Set player: ");
      set_ack(itf, 0x80);

      uint8_t player = data[11] & 0xF;

      switch(player)
      {
          default:
          case 1:
              printf("1\n");
              break;

          case 3:
              printf("2\n");
              break;

          case 7:
              printf("3\n");
              break;

          case 15:
              printf("4\n");
              break;
      }
      break;

    default:
      printf("Unhandled: %X\n", command);
      for(uint16_t i = 0; i < len; i++)
      {
        printf("%X, ", data[i]);
      }
      printf("\n");
      set_ack(itf, 0x80);
      break;
  }

  printf("Sent: ");
  for(uint8_t i = 0; i < 32; i++)
  {
    printf("%X, ", (unsigned int) _switch_command_buffer[i]);
  }
  printf("\n");

  tud_hid_n_report(itf, 0x21, _switch_command_buffer[itf], SWPRO_HID_REPORT_LEN);
}

// Handles an OUT report and responds accordingly.
// Returns true if a reply was sent.
bool report_handler(uint8_t itf, uint8_t report_id, const uint8_t *data, uint16_t len, const sw_input_s *input_data)
{

  switch(report_id)
  {
    // We have command data. Any rumble in the report was already taken in
    // when it arrived (see tud_hid_set_report_cb).
    case SW_OUT_ID_RUMBLE_CMD:
      command_handler(itf, data[10], data, len, input_data);
      return true;

    case SW_OUT_ID_INFO:
      return info_handler(itf, data[1]);

    default:
      printf("Unknown report: %X\n", report_id);
      return false;
  }
}

uint8_t _unknown_thing()
{
  static uint8_t out = 0xA;
  if (out == 0xA) out = 0xB;
  else if (out == 0xB ) out = 0xC;
  else out = 0xA;

  return out;
}

// PUBLIC FUNCTIONS
void switch_commands_process(uint8_t itf, sw_input_s *input_data)
{
  if(itf >= 4) return;

  uint8_t head = _switch_fifo_head[itf];
  const uint8_t tail = _switch_fifo_tail[itf];

  // Back after a gap (the controller was unplugged): the host gave up on the
  // older commands long ago, so only the newest is kept
  const uint32_t now = adapter_ll_get_timestamp_us();
  if(((uint32_t) (now - _switch_last_process_us[itf]) > SW_CMD_IDLE_US) && (head != tail))
  {
    head = (uint8_t) (tail - 1);
    _switch_fifo_head[itf] = head;
  }
  _switch_last_process_us[itf] = now;

  // Answer one waiting command per report slot
  if(head != tail)
  {
    const sw_pending_s *pending = &_switch_fifo[itf][head & (SW_CMD_FIFO_DEPTH - 1)];
    const bool replied = report_handler(itf, pending->report_id, pending->data, pending->len, input_data);
    _switch_fifo_head[itf] = (uint8_t) (head + 1);

    if(replied) return;
  }

  // Otherwise send the normal input report
  if(_switch_reporting_mode[itf] == 0x30)
  {
    clear_report(itf);
    set_report_id(itf, 0x30);
    set_timer(itf);
    set_battconn(itf);

    // END DEBUG
    //imu_switch_buffer_out(&_switch_command_buffer[12]);

    // Set input data
    set_inputdata(itf, input_data);
    _switch_command_buffer[itf][11]  = _unknown_thing();

    //printf("V: %d, %d\n", _switch_command_buffer[46], _switch_command_buffer[47]);

    tud_hid_n_report(itf, _switch_command_report_id[itf], _switch_command_buffer[itf], SWPRO_HID_REPORT_LEN);
  }
}

void switch_commands_set_empty(uint8_t mask)
{
  _switch_empty_mask = mask;
}

uint8_t switch_commands_missed(void)
{
  return _switch_missed_mask;
}

void switch_commands_clear_missed(void)
{
  _switch_missed_mask = 0;
}

void switch_commands_future_handle(uint8_t itf, uint8_t report_id, const uint8_t *data, uint16_t len)
{
  if(itf >= 4) return;

  // The two requests a host opens with (who are you, and the handshake),
  // sent to an interface with no controller behind it
  if((report_id == SW_OUT_ID_INFO) && (len > 1) && ((data[1] == 0x01) || (data[1] == 0x02))
     && (_switch_empty_mask & (1 << itf)))
  {
    _switch_missed_mask |= (uint8_t) (1 << itf);
  }

  const uint8_t head = _switch_fifo_head[itf];
  const uint8_t tail = _switch_fifo_tail[itf];

  // Full: this command is dropped and the host will ask again
  if((uint8_t) (tail - head) >= SW_CMD_FIFO_DEPTH) return;

  sw_pending_s *slot = &_switch_fifo[itf][tail & (SW_CMD_FIFO_DEPTH - 1)];

  if(len > SW_REPORT_SIZE) len = SW_REPORT_SIZE;

  slot->report_id = report_id;
  slot->len = len;
  memcpy(slot->data, data, len);
  memset(&slot->data[len], 0, SW_REPORT_SIZE - len);

  // Publish the entry only once it is complete
  _switch_fifo_tail[itf] = (uint8_t) (tail + 1);
}

void switch_commands_bulkset(uint8_t itf, uint8_t start_idx, uint8_t* data, uint8_t len)
{
  memcpy(&_switch_command_buffer[itf][start_idx], data, len);
}
