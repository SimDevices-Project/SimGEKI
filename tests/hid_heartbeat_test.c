/* gcc -std=c99 -fshort-enums -Isdk/Debug -Isdk/Peripheral/inc -Isrc/lib -Isrc/usblib/config -Isrc/usblib/usb_driver/inc tests/hid_heartbeat_test.c -o hid_heartbeat_test */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#define __CH32V20x_H
#define __BSP_H
#define __IO volatile
#define __packed __attribute__((packed))
#define xdata
typedef enum { DISABLE, ENABLE } FunctionalState;
#include "../src/lib/hidio.c"

static RamData settings = { .DeviceMode = 1 };
RamData *GlobalData = &settings;
static uint8_t report[64];
static unsigned elapsed, nextHeartbeat, writes, lastWrite;
static uint16_t keys;
static void (*heartbeat)(void);

uint8_t setInterval(void (*callback)(void), uint32_t period)
{
  assert(callback == HIDIO_SGIO4_Heartbeat && period == 5 && !heartbeat);
  heartbeat = callback;
  nextHeartbeat = elapsed + period;
  return 0;
}
uint8_t USBD_ENDPx_DataUp(uint8_t ep, uint8_t *buf, uint16_t len)
{
  assert(ep == ENDP1 && len == sizeof(report));
  memcpy(report, buf, len);
  writes++;
  lastWrite = elapsed;
  return USB_SUCCESS;
}
void clearTimeout(uint8_t id) {}
uint8_t setTimeout(void (*fn)(void), uint32_t ms) { assert(0); return 0; }
void Sleep_Alive(void) {}
void KeyScan_Init(void) {}
void KeyScan_Scan(void) {}
uint8_t KeyScan_GetKeyDebouncedStatus(uint8_t i) { return (keys >> i) & 1; }
uint16_t KeyScan_GetAllKeyDebouncedStatus(void) { return keys; }
void Roller_Init(void) {}
void Roller_Update(void) {}
uint16_t Roller_GetValue(void) { return 0x1234; }
uint8_t SP_INPUT_OnDataUpdate_Handler(void) { assert(0); return USB_ERROR; }
void LED_7C_Set(LED_7C_Tag i, LED_State r, LED_State g, LED_State b) {}

static void tick(void)
{
  elapsed++;
  HIDIO_Update();
  if (elapsed == nextHeartbeat) {
    heartbeat();
    nextHeartbeat += 5;
  }
}
static void command(uint8_t cmd)
{
  HID_Buffer_OUT[0] = 0x10;
  HID_Buffer_OUT[1] = cmd;
  HIDIO_Receive_Handler();
}
int main(void)
{
  assert(sizeof(DataUpload) == 64 && offsetof(DataUpload, coin) == 25);
  assert(offsetof(DataUpload, buttons) == 29 && offsetof(DataUpload, systemStatus) == 33);
  HIDIO_Init();
  tick();
  assert(writes == 1 && report[0] == 1 && report[1] == 0xcb && report[2] == 0xed);
  command(CLEAR_BOARD_STATUS);
  keys = 2;
  tick();
  assert(writes == 2 && report[29] == 1 && report[33] == 0 && report[34] == 0);
  command(SET_COMM_TIMEOUT);
  command(SET_SAMPLING_COUNT);
  while (elapsed < 10) tick();
  assert(writes == 4 && lastWrite == 10 && (report[33] & 0x30) == 0x30);
  return 0;
}
