"""Run with python tests/pn532_uart_queue_test.py (requires host gcc)."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "src/lib/pn532_uart.c").read_text(encoding="utf-8")
queue = source[source.index("void USART1_IRQHandler(void)\n{"):
               source.index("void PN532_UART_GetResponse(uint8_t *buf, uint8_t *len)\n{")]
test = r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
#define RX_BUFFER_COUNT 4
#define RX_BUFFER_SIZE 128
#define USART_FLAG_RXNE 32
#define USART_FLAG_IDLE 16
#define USART_FLAG_ORE 8
#define USART_FLAG_NE 4
#define USART_FLAG_FE 2
#define USART_FLAG_PE 1
static struct {uint16_t STATR, DATAR;} usart;
#define USART1 (&usart)
static uint32_t IRQ_Save(void){return 0;}
static void IRQ_Restore(uint32_t state){}
static uint8_t PN532_UART_DIRECT, RxReadIndex, RxWriteIndex, RxBufferCount, RxDropCurrentFrame;
static uint8_t RxBuffer[4][128], RxIndex[4];
static uint8_t forwarded[256];
static unsigned forwarded_size;
static uint8_t reuse_slot;
static struct {
  uint8_t PutCharBuff_First, PutCharBuff_Last, PutCharBuff_Len, Tx_Full;
} cdc_card_io = {.PutCharBuff_Len=192};
static void CDC_CARD_IO_PutChar(uint8_t value) {
  cdc_card_io.PutCharBuff_Last = (cdc_card_io.PutCharBuff_Last + 1) % cdc_card_io.PutCharBuff_Len;
  assert(!cdc_card_io.Tx_Full && cdc_card_io.PutCharBuff_Last != cdc_card_io.PutCharBuff_First);
  forwarded[forwarded_size++] = value;
  if (reuse_slot) {
    memset(RxBuffer[3], 0xA5, sizeof(RxBuffer[3]));
    reuse_slot = 0;
  }
}
''' + queue + r'''
int main(void) {
  uint8_t ack[] = {0, 0, 0xFF, 0, 0xFF, 0};
  uint8_t response[] = {0, 0, 0xFF, 2, 0xFE, 0xD5, 0x15, 0x16, 0};
  uint8_t out[128], size = 0;
  /* Two queued items across ring wraparound must be delivered separately. */
  memcpy(RxBuffer[3], ack, sizeof(ack)); RxIndex[3] = sizeof(ack);
  memcpy(RxBuffer[0], response, sizeof(response)); RxIndex[0] = sizeof(response);
  RxReadIndex = 3; RxBufferCount = 2;
  PN532_UART_Check(out, &size);
  assert(size == sizeof(ack) && memcmp(out, ack, size) == 0);
  assert(RxBufferCount == 1 && RxReadIndex == 0);
  PN532_UART_Check(out, &size);
  assert(size == sizeof(response) && memcmp(out, response, size) == 0);
  assert(RxBufferCount == 0);
  size = 0;
  PN532_UART_Check(out, &size);
  assert(size == 0);
  /* Passthrough still forwards every queued byte in one call. */
  PN532_UART_DIRECT = 2; RxReadIndex = 3; RxBufferCount = 2;
  reuse_slot = 1; /* ISR can recycle a slot during a long CDC transfer. */
  PN532_UART_Check(out, &size);
  assert(RxBufferCount == 0 && size == 0);
  assert(forwarded_size == sizeof(ack) + sizeof(response));
  assert(memcmp(forwarded, ack, sizeof(ack)) == 0);
  assert(memcmp(forwarded + sizeof(ack), response, sizeof(response)) == 0);
  /* Only the bad UART byte is dropped during raw, receive-only passthrough. */
  RxBufferCount=2;RxWriteIndex=1;RxIndex[1]=3;forwarded_size=0;
  PN532_UART_EnablePassthrough();
  usart.STATR=USART_FLAG_RXNE;usart.DATAR=0xE0;USART1_IRQHandler();
  usart.STATR|=USART_FLAG_FE;usart.DATAR=42;USART1_IRQHandler();
  usart.STATR=USART_FLAG_RXNE|USART_FLAG_IDLE;usart.DATAR=0xD0;USART1_IRQHandler();
  PN532_UART_Check(out,&size);
  assert(forwarded_size==2 && forwarded[0]==0xE0 && forwarded[1]==0xD0);
  /* Leave the last CDC byte free, even across wrap. The existing UART queue
     discards the oldest complete segment if a paused host falls behind. */
  forwarded_size=0;cdc_card_io.PutCharBuff_First=2;cdc_card_io.PutCharBuff_Last=191;
  for(unsigned segment=0;segment<4;segment++){
    for(unsigned i=0;i<3;i++){
      usart.STATR=USART_FLAG_RXNE | (i==2 ? USART_FLAG_IDLE : 0);
      usart.DATAR=segment;USART1_IRQHandler();
    }
    PN532_UART_Check(out,&size);assert(!forwarded_size);
  }
  assert(RxBufferCount==3);
  const uint8_t retained[]={1,1,1,2,2,2,3,3,3};
  cdc_card_io.PutCharBuff_First=3;PN532_UART_Check(out,&size);
  assert(RxBufferCount==2 && forwarded_size==3 && !memcmp(forwarded,retained,3));
  cdc_card_io.PutCharBuff_First=cdc_card_io.PutCharBuff_Last;cdc_card_io.Tx_Full=1;
  PN532_UART_Check(out,&size);assert(RxBufferCount==2 && forwarded_size==3);
  cdc_card_io.Tx_Full=0;PN532_UART_Check(out,&size);
  assert(!RxBufferCount && forwarded_size==sizeof(retained) && !memcmp(forwarded,retained,sizeof(retained)));
  /* A damaged PN532 frame must not become a card result. */
  PN532_UART_DIRECT=0;usart.STATR=USART_FLAG_RXNE;USART1_IRQHandler();
  usart.STATR=USART_FLAG_ORE|USART_FLAG_IDLE;USART1_IRQHandler();
  assert(RxBufferCount==0 && !RxDropCurrentFrame);
  return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="simgeki-pn532-queue-test-") as directory:
    path = Path(directory)
    (path / "test.c").write_text(test, encoding="utf-8")
    subprocess.run(["gcc", "-std=c99", str(path / "test.c"),
                    "-o", str(path / "test.exe")], check=True)
    subprocess.run([str(path / "test.exe")], check=True)
print("PASS: ACK/response order, ring wraparound, passthrough, UART errors, host backpressure")
