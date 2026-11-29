/* gcc -std=c99 -fshort-enums -Isdk/Debug -Isdk/Peripheral/inc -Isrc/lib -Isrc/usblib/config -Isrc/usblib/usb_driver/inc tests/cdc_reader_session_test.c -o cdc_reader_session_test */
#include <assert.h>
#include <stdint.h>
#include <string.h>

#define __CH32V20x_H
#define __BSP_H
#define __IO volatile
#define __packed __attribute__((packed))
#define xdata
#define xdata_rodata
typedef enum { DISABLE, ENABLE } FunctionalState;
#define USART1 1
#define USART_FLAG_TXE 1
#define RESET 0
#define USART_SendData(port, value) assert(0)
#define USART_GetFlagStatus(port, flag) 1

static uint32_t IRQ_Save(void) { return 0; }
static void IRQ_Restore(uint32_t state) { (void)state; }

#include "../src/lib/cdc.c"

volatile uint32_t bDeviceState = CONFIGURED;
volatile uint8_t PN532_UART_DIRECT;
static uint8_t sent[1024];
static size_t sent_len;
static unsigned out_ready = 1, read_enabled = 1, fail_next_in, polls, colors;

uint16_t GetEPTxStatus(uint8_t ep) { return read_enabled ? EP_TX_NAK : EP_TX_VALID; }
void SetEPRxValid(uint8_t ep) { assert(ep == CDC_CARD_IO_EP); out_ready = 1; }
uint8_t USBD_ENDPx_DataUp(uint8_t ep, uint8_t *data, uint16_t size)
{
  assert(ep == CDC_CARD_IO_EP && read_enabled && size <= ENDP3_PACKET_SIZE);
  if (fail_next_in) {
    fail_next_in = 0;
    return USB_ERROR;
  }
  assert(sent_len + size <= sizeof(sent));
  memcpy(sent + sent_len, data, size);
  sent_len += size;
  return USB_SUCCESS;
}

void PN532_Polling(void) { polls++; }
uint8_t PN532_CanAcceptRequest(void) { return 1; }
void PN532_setRFField(uint8_t auto_rf, uint8_t on) { assert(0); }
void PN532_felica_through(void)
{
  const AIME_Request *req = (const AIME_Request *)cdc_card_io.Req_PacketBuf;
  assert(req->encap_code == 6 && req->numBlock == 4);
}
void PN532_mifareclassic_ReadDataBlock(uint8_t block, uint8_t *data) { assert(0); }
void PN532_mifareclassic_AuthenticateBlock(uint8_t *uid, uint8_t len, uint32_t block,
                                          uint8_t type, uint8_t *key) { assert(0); }
bool FelicaInject_EmulateMifareAuth(const uint8_t uid[4]) { return false; }
bool FelicaInject_EmulateMifareRead(uint8_t block, uint8_t data[16]) { return false; }
void Sleep_Alive(void) {}
void LED_RGB_SetPort(LED_RGB_Port port, uint8_t r, uint8_t g, uint8_t b)
{
  assert(port == LED_RGB_PORT_UART && r == 1 && g == 2 && b == 3);
  colors++;
}
void LED_RGB_Set(LED_RGB_Port port, uint8_t i, uint8_t r, uint8_t g, uint8_t b) {}

static void tick(void)
{
  for (unsigned i = 0; i < 16; i++) CDC_Check();
}

static void out(const uint8_t *data, size_t n)
{
  assert(out_ready && !cdc_card_io.Rx_Pending && n && n <= ENDP3_PACKET_SIZE);
  out_ready = 0;
  memcpy(cdc_card_io.Rx_PendingBuf, data, n);
  cdc_card_io.Rx_CurPos = 0;
  cdc_card_io.Rx_Pending = n;
  tick();
}

static void expect(const uint8_t *data, size_t n)
{
  assert(sent_len == n && memcmp(sent, data, n) == 0);
  sent_len = 0;
}

static const uint8_t fw[] = {0xE0, 5, 0, 1, 0x30, 0, 0x36};
static const uint8_t version[] = {0xE0, 7, 0, 1, 0x30, 0, 1, 0x94, 0xCD};

static void check_frames(void)
{
  uint8_t bad[] = {0xE0, 5, 0, 1, 0x30, 0, 0};
  uint8_t bad_lengths[] = {0xE0, 4, 0, 0, 0, 0, 0, 0xE0, 5, 0, 1, 0x30, 1, 0x37, 0xE0, 65};
  uint8_t zeros[ENDP3_PACKET_SIZE] = {0};
  out(fw + 1, sizeof(fw) - 1);
  out(bad, sizeof(bad));
  out(bad_lengths, sizeof(bad_lengths));
  for (unsigned i = 0; i < 4; i++) out(zeros, sizeof(zeros));
  CDC_CARD_IO_SendDataReady(); /* stray completion while idle */
  tick();
  assert(sent_len == 0 && polls == 0);
  fail_next_in = 1;
  out(fw, sizeof(fw));
  assert(!fail_next_in);
  expect(version, sizeof(version));

  /* Escaped sequence number on input and output, split inside the escape. */
  const uint8_t esc_seq[] = {0xE0, 5, 0, 0xD0, 0xDF, 0x30, 0, 0x15};
  const uint8_t esc_version[] = {0xE0, 7, 0, 0xD0, 0xDF, 0x30, 0, 1, 0x94, 0xAC};
  uint8_t first_packet[ENDP3_PACKET_SIZE] = {0};
  memcpy(first_packet + sizeof(first_packet) - 4, esc_seq, 4);
  out(first_packet, sizeof(first_packet));
  assert(sent_len == 0);
  out(esc_seq + 4, sizeof(esc_seq) - 4);
  expect(esc_version, sizeof(esc_version));

  const uint8_t esc_checksum[] = {0xE0, 5, 0, 0x9B, 0x30, 0, 0xD0, 0xCF};
  const uint8_t checksum_version[] = {0xE0, 7, 0, 0x9B, 0x30, 0, 1, 0x94, 0x67};
  out(esc_checksum, 7);
  assert(sent_len == 0);
  out(esc_checksum + 7, 1);
  expect(checksum_version, sizeof(checksum_version));
}

static void check_async_and_backpressure(void)
{
  const uint8_t two_requests[] = {0xE0, 5, 0, 2, 0x42, 0, 0x49,
                                 0xE0, 5, 0, 1, 0x30, 0, 0x36};
  const uint8_t replies[] = {0xE0, 7, 0, 2, 0x42, 0, 1, 0, 0x4C,
                             0xE0, 7, 0, 1, 0x30, 0, 1, 0x94, 0xCD};
  read_enabled = 0;
  out(two_requests, sizeof(two_requests));
  assert(polls == 1 && sent_len == 0);
  const AIME_Request *req = (AIME_Request *)cdc_card_io.Req_PacketBuf;
  assert(req->seq_no == 2 && req->cmd == CMD_CARD_DETECT);
  AIME_Response *res = (AIME_Response *)cdc_card_io.Res_PacketBuf;
  res->payload_len = 1;
  res->count = 0;
  CDC_CARD_IO_SendDataReady();
  tick();
  assert(sent_len == 0);
  read_enabled = 1;
  tick();
  expect(replies, sizeof(replies));
  assert(out_ready);
}

static void check_reader_lights(void)
{
  const uint8_t color[] = {0xE0, 8, 8, 1, 0x81, 3, 1, 2, 3, 0x9B};
  const uint8_t led[] = {0xE0, 7, 8, 4, 0x80, 2, 1, 2, 0x98};
  const uint8_t fade[] = {0xE0, 14, 8, 2, 0x82, 9, 1, 2, 3, 0, 0, 0, 0, 0, 0, 0xA9};
  for (unsigned i = 0; i < 100; i++) {
    out(color, sizeof(color));
    out(led, sizeof(led));
    out(fade, sizeof(fade));
  }
  assert(colors == 100 && !sent_len);
  const uint8_t info[] = {0xE0, 5, 8, 3, 0xF0, 0, 0};
  const uint8_t expected[] = {0xE0,18,8,3,0xF0,0,12,'0','0','0','-','0','0','0','0','0',0xFF,0x11,0x40,0x16};
  out(info, sizeof(info));
  expect(expected, sizeof(expected));
}

static void check_four_block_reply(void)
{
  const uint8_t request[] = {
    0xE0, 35, 0, 4, 0x71, 30,
    0xD0,0xDF, 0xD0,0xDF, 0xD0,0xDF, 0xD0,0xDF, 0xD0,0xDF, 0xD0,0xDF, 0xD0,0xDF, 0xD0,0xDF,
    22, 6,
    0xD0,0xDF, 0xD0,0xDF, 0xD0,0xDF, 0xD0,0xDF, 0xD0,0xDF, 0xD0,0xDF, 0xD0,0xDF, 0xD0,0xDF,
    1, 0x0B, 0, 4, 0x80,0, 0x80,1, 0x80,2, 0x80,3, 0xE8
  };
  read_enabled = 0;
  out(request, ENDP3_PACKET_SIZE);
  out(request + ENDP3_PACKET_SIZE, sizeof(request) - ENDP3_PACKET_SIZE);
  AIME_Response *res = (AIME_Response *)cdc_card_io.Res_PacketBuf;
  res->encap_len = res->payload_len = 77;
  res->encap_code = 7;
  res->numBlock = 4;
  memset(res->encap_IDm, 0xE0, sizeof(res->encap_IDm));
  memset(res->blockData, 0xD0, sizeof(res->blockData));
  CDC_CARD_IO_SendDataReady();
  tick();
  assert(!sent_len && !cdc_card_io.Tx_Full);
  unsigned queued = (cdc_card_io.PutCharBuff_Last + cdc_card_io.PutCharBuff_Len -
                     cdc_card_io.PutCharBuff_First) % cdc_card_io.PutCharBuff_Len;
  assert(queued == 157);
  read_enabled = 1;
  tick();
  uint8_t expected[157] = {0xE0, 83, 0, 4, 0x71, 0, 77, 77, 7};
  size_t n = 9;
  for (unsigned i = 0; i < 8; i++) { expected[n++] = 0xD0; expected[n++] = 0xDF; }
  expected[n++] = 0; expected[n++] = 0; expected[n++] = 4;
  for (unsigned i = 0; i < 64; i++) { expected[n++] = 0xD0; expected[n++] = 0xCF; }
  expected[n++] = 0x6D;
  expect(expected, n);
}

int main(void)
{
  CDC_Init();
  check_frames();
  check_reader_lights();
  check_async_and_backpressure();
  check_four_block_reply();
  return 0;
}
