#include "cdc.h"
#include "comio.h"

#include "usb_pwr.h"
#include "usb_lib.h"
#include "usb_prop.h"

#include "led.h"
#include "sleep.h"

#include "pn532.h"
#include "pn532_uart.h"
#include "felica-inject.h"

#include <string.h>

// 初始化波特率为115200，1停止位，无校验，8数据位。
uint8_t LineCoding[LINECODING_SIZE] = {0x00, 0xC2, 0x01, 0x00, 0x00, 0x00, 0x08};

#define LEDIO_PACKET_SIZE  ENDP2_PACKET_SIZE
#define CARDIO_PACKET_SIZE ENDP3_PACKET_SIZE

#define CDC_PUTCHARBUF_LEN 128
#define CDC_PENDINGBUF_LEN 32
#define CARD_SESSION_IDLE_MS 1000
// Board info is the largest LED reply. Only the sync byte is never escaped.
#define LED_MAX_REPLY_SIZE (1 + 2 * (3 + 3 + 16 + 1))

uint8_t ledIO_PutCharBuf[CDC_PUTCHARBUF_LEN];
// Holds one fully escaped four-block FeliCa read response (at most 169 bytes).
uint8_t cardIO_PutCharBuf[192];

uint8_t ledIO_Rx_PendingBuf[CDC_PENDINGBUF_LEN];
uint8_t cardIO_Rx_PendingBuf[CDC_PENDINGBUF_LEN];

uint8_t usb_DataUpBuf[CDC_USB_BUFF_SIZE];

uint8_t ledIO_PacketBuf[256];
uint8_t cardIO_PacketBuf[64];

uint8_t ledIO_ResponseStringBuf[64];
uint8_t cardIO_ResponseStringBuf[128];

CDC_Struct cdc_led_io;
CDC_Struct cdc_card_io;

extern uint8_t key_A[6];
extern uint8_t key_B[6];

static uint8_t cardIO_SendDataReady_Flag;
static uint8_t cardIO_RequestPending;
static uint8_t cardIO_Scanning;
// STOP ends discovery, but the host may still address the card found by DETECT.
static uint8_t cardIO_Selected;
static uint16_t cardIO_IdleMs;
static uint8_t cardIO_NormalMode;

xdata void CDC_Init()
{
  cardIO_Scanning = 0;
  cardIO_Selected = 0;
  cardIO_IdleMs = 0;
  cardIO_NormalMode = 0;
  cdc_led_io.PutCharBuff       = ledIO_PutCharBuf;
  cdc_led_io.PutCharBuff_Last  = 0;
  cdc_led_io.PutCharBuff_First = 0;
  cdc_led_io.PutCharBuff_Len   = sizeof(ledIO_PutCharBuf);
  cdc_led_io.USB_EndPoint      = CDC_LED_IO_EP;
  cdc_led_io.USB_PacketSize    = LEDIO_PACKET_SIZE;
  cdc_led_io.Tx_Full           = 0;
  cdc_led_io.Rx_Pending        = 0;
  cdc_led_io.Rx_PendingBuf     = ledIO_Rx_PendingBuf;
  cdc_led_io.Rx_CurPos         = 0;
  cdc_led_io.Req_PacketPos     = 0;
  cdc_led_io.Req_PacketBuf     = ledIO_PacketBuf;
  cdc_led_io.Res_PacketBuf     = ledIO_ResponseStringBuf;

  cdc_card_io.PutCharBuff       = cardIO_PutCharBuf;
  cdc_card_io.PutCharBuff_Last  = 0;
  cdc_card_io.PutCharBuff_First = 0;
  cdc_card_io.PutCharBuff_Len   = sizeof(cardIO_PutCharBuf);
  cdc_card_io.USB_EndPoint      = CDC_CARD_IO_EP;
  cdc_card_io.USB_PacketSize    = CARDIO_PACKET_SIZE;
  cdc_card_io.Tx_Full           = 0;
  cdc_card_io.Rx_Pending        = 0;
  cdc_card_io.Rx_PendingBuf     = cardIO_Rx_PendingBuf;
  cdc_card_io.Rx_CurPos         = 0;
  cdc_card_io.Req_PacketPos     = 0;
  cdc_card_io.Req_PacketBuf     = cardIO_PacketBuf;
  cdc_card_io.Res_PacketBuf     = cardIO_ResponseStringBuf;
}

void CDC_IO_USB_Poll(CDC_Struct *IO)
{
  uint8_t usb_tx_len;
  uint32_t interruptState = IRQ_Save();
  if (bDeviceState != CONFIGURED) {
    // USB 未枚举时，直接清空待发送队列，避免阻塞与历史数据堆积。
    IO->PutCharBuff_First = IO->PutCharBuff_Last;
    IO->Tx_Full           = 0;
    IRQ_Restore(interruptState);
    return;
  }

  // 只有在端点空闲的时候才能发送数据
  if (GetEPTxStatus(IO->USB_EndPoint) == EP_TX_NAK) {

    if (IO->PutCharBuff_First != IO->PutCharBuff_Last || IO->Tx_Full) {
      // 计算可发送数据长度
      if (IO->PutCharBuff_First < IO->PutCharBuff_Last) {
        usb_tx_len = IO->PutCharBuff_Last - IO->PutCharBuff_First;
      } else {
        usb_tx_len = IO->PutCharBuff_Len - IO->PutCharBuff_First;
      }

      // 限制单次发送长度
      if (usb_tx_len > IO->USB_PacketSize) {
        usb_tx_len = IO->USB_PacketSize;
      }

      // 复制数据
      memcpy(usb_DataUpBuf, &IO->PutCharBuff[IO->PutCharBuff_First], usb_tx_len);

      // The IN completion callback uses the committed queue length to decide on a ZLP.
      if (USBD_ENDPx_DataUp(IO->USB_EndPoint, usb_DataUpBuf, usb_tx_len) == USB_SUCCESS) {
        IO->PutCharBuff_First = (IO->PutCharBuff_First + usb_tx_len) % IO->PutCharBuff_Len;
        IO->Tx_Full = 0;
      }
    }
  }
  IRQ_Restore(interruptState);
}

void CDC_IO_PutChar(CDC_Struct *IO, uint8_t tdata)
{
  // USB 未枚举时，直接丢弃当前发送数据。
  if (bDeviceState != CONFIGURED) {
    IO->PutCharBuff_First = IO->PutCharBuff_Last;
    IO->Tx_Full           = 0;
    return;
  }

  // Never wait for a host read in the cooperative scheduler.
  if (IO->Tx_Full) return;
  IO->PutCharBuff[IO->PutCharBuff_Last++] = tdata;
  if (IO->PutCharBuff_Last >= IO->PutCharBuff_Len) {
    // Rotate the tail to the beginning of the buffer
    IO->PutCharBuff_Last = 0;
  }

  if (IO->PutCharBuff_Last == IO->PutCharBuff_First) {
    // Buffer is full
    IO->Tx_Full = 1;
  }
}

void CDC_LED_IO_PutChar(uint8_t tdata)
{
  CDC_IO_PutChar(&cdc_led_io, tdata);
}

void CDC_CARD_IO_PutChar(uint8_t tdata)
{
  CDC_IO_PutChar(&cdc_card_io, tdata);
#if PN532_UART_FORWARD == 1
  CDC_LED_IO_PutChar(tdata);
#endif
}

void CDC_LED_IO_Handler()
{
  uint8_t checksum, i; // Response flag, also use for checksum & i
  IO_Packet *reqPacket  = (IO_Packet *)cdc_led_io.Req_PacketBuf;
  IO_Packet *resPackect = (IO_Packet *)cdc_led_io.Res_PacketBuf;

  memset(resPackect, 0x00, 64); // Clear resPackect

  resPackect->sync      = 0xE0;
  resPackect->srcNodeId = reqPacket->dstNodeId;
  resPackect->dstNodeId = reqPacket->srcNodeId;

  resPackect->response.status  = ACK_OK;
  resPackect->response.report  = REPORT_OK;
  resPackect->response.command = reqPacket->request.command;

  switch (reqPacket->request.command) {
    case CMD_RESET:
      LED_RGB_SetPort(LED_RGB_PORT_LEFT, 0, 0, 0);
      LED_RGB_SetPort(LED_RGB_PORT_RIGHT, 0, 0, 0);
      resPackect->length = 0;
      break;
    case CMD_SET_TIMEOUT:
      resPackect->response.data[0] = reqPacket->request.data[0];
      resPackect->response.data[1] = reqPacket->request.data[1];
      resPackect->length           = 2;
      break;
    case CMD_SET_DISABLE:
      resPackect->response.data[0] = reqPacket->request.data[0];
      resPackect->length           = 1;
      break;
    case CMD_EXT_BOARD_SET_LED_RGB_DIRECT:

      LED_RGB_Set(LED_RGB_PORT_LEFT, 0, reqPacket->request.data[0], reqPacket->request.data[1], reqPacket->request.data[2]); // Left
      LED_RGB_Set(LED_RGB_PORT_LEFT, 1, reqPacket->request.data[0], reqPacket->request.data[1], reqPacket->request.data[2]);
      LED_RGB_Set(LED_RGB_PORT_LEFT, 2, reqPacket->request.data[0], reqPacket->request.data[1], reqPacket->request.data[2]);
      LED_RGB_Set(LED_RGB_PORT_LEFT, 3, reqPacket->request.data[3], reqPacket->request.data[4], reqPacket->request.data[5]);
      LED_RGB_Set(LED_RGB_PORT_LEFT, 4, reqPacket->request.data[3], reqPacket->request.data[4], reqPacket->request.data[5]);
      LED_RGB_Set(LED_RGB_PORT_LEFT, 5, reqPacket->request.data[3], reqPacket->request.data[4], reqPacket->request.data[5]);

      for (i = 2; i < RGB_COUNT_PER_PORT - 6; i++) {
        LED_RGB_Set(LED_RGB_PORT_LEFT, i + 4, reqPacket->request.data[i * 3], reqPacket->request.data[1 + i * 3], reqPacket->request.data[2 + i * 3]);
      }

      LED_RGB_Set(LED_RGB_PORT_RIGHT, 0, reqPacket->request.data[180], reqPacket->request.data[181], reqPacket->request.data[182]); // Right
      LED_RGB_Set(LED_RGB_PORT_RIGHT, 1, reqPacket->request.data[180], reqPacket->request.data[181], reqPacket->request.data[182]);
      LED_RGB_Set(LED_RGB_PORT_RIGHT, 2, reqPacket->request.data[180], reqPacket->request.data[181], reqPacket->request.data[182]);
      LED_RGB_Set(LED_RGB_PORT_RIGHT, 3, reqPacket->request.data[177], reqPacket->request.data[178], reqPacket->request.data[179]);
      LED_RGB_Set(LED_RGB_PORT_RIGHT, 4, reqPacket->request.data[177], reqPacket->request.data[178], reqPacket->request.data[179]);
      LED_RGB_Set(LED_RGB_PORT_RIGHT, 5, reqPacket->request.data[177], reqPacket->request.data[178], reqPacket->request.data[179]);

      for (i = 2; i < RGB_COUNT_PER_PORT - 6; i++) {
        LED_RGB_Set(LED_RGB_PORT_RIGHT, i + 4, reqPacket->request.data[180 - i * 3], reqPacket->request.data[181 - i * 3], reqPacket->request.data[182 - i * 3]);
      }

      return; // 不发送回复数据
      break;
    case CMD_EXT_BOARD_INFO:
      memcpy(resPackect->response.data, "15093-06", 8);
      resPackect->response.data[8] = 0x0A;
      memcpy(resPackect->response.data + 9, "6710A", 5);
      resPackect->response.data[14] = 0xFF;
      resPackect->response.data[15] = 0xA0; // revision
      resPackect->length            = 0x10;
      break;
    case CMD_EXT_BOARD_STATUS:
      resPackect->response.data[0] = 0x00; // boardFlag
      resPackect->response.data[1] = 0x00; // uartFlag
      resPackect->response.data[2] = 0x00; // cmdFlag
      resPackect->length           = 0x03;
      break;
    case CMD_EXT_FIRM_SUM:
      resPackect->response.data[0] = 0xAA;
      resPackect->response.data[1] = 0x53;
      resPackect->length           = 0x02;
      break;
    case CMD_EXT_PROTOCOL_VERSION:
      resPackect->response.data[0] = 0x01;
      resPackect->response.data[1] = 0x01; // major
      resPackect->response.data[2] = 0x00; // minor
      resPackect->length           = 0x03;
      break;
    default:
      resPackect->response.status = ACK_INVALID;
      resPackect->length          = 0x00;
      break;
  }

  checksum = 0;

  resPackect->length += 3;

  checksum += resPackect->dstNodeId;
  checksum += resPackect->srcNodeId;
  checksum += resPackect->length;
  checksum += resPackect->response.status;
  checksum += resPackect->response.command;
  checksum += resPackect->response.report;

  for (i = 0; i < resPackect->length - 3; i++) {
    checksum += resPackect->response.data[i];
  }
  resPackect->response.data[resPackect->length - 3] = checksum;

  CDC_LED_IO_PutChar(resPackect->sync);
  for (i = 1; i < resPackect->length + 5; i++) {
    if (resPackect->buffer[i] == 0xE0 || resPackect->buffer[i] == 0xD0) {
      CDC_LED_IO_PutChar(0xD0);
      CDC_LED_IO_PutChar(resPackect->buffer[i] - 1);
    } else {
      CDC_LED_IO_PutChar(resPackect->buffer[i]);
    }
  }

  Sleep_Alive();
}

#define CARD_READER_RATE_HI  1
#define CARD_READER_RATE_LOW 0
#define CARD_READER_RATE     CARD_READER_RATE_HI

const uint8_t CARD_READER_FW_VERSION_HIRATE[2]   = "\x94";
const uint8_t CARD_READER_FW_VERSION_LOWRATE[24] = "TN32MSEC003S F/W Ver1.2";

const uint8_t CARD_READER_VERSION_HIRATE[10]  = "837-15396";
const uint8_t CARD_READER_VERSION_LOWRATE[24] = "TN32MSEC003S H/W Ver3.0";

const uint8_t CARD_READER_EXTRA_INFO_HIRATE[13]  = "000-00000\xFF\x11\x40";
const uint8_t CARD_READER_EXTRA_INFO_LOWRATE[10] = "15084\xFF\x10\x00\x12";

// F1 before the first 0x62, as returned by the 837-15396.
static const uint8_t cardReaderStartupInfo[] = "15396-  \n06724\xFF\x90\x01\x00";

static void CDC_CARD_IO_TrackSession(const AIME_Response *res)
{
  if (res->status != STATUS_OK) return;
  switch (res->cmd) {
    case CMD_START_POLLING:
      cardIO_Scanning = 1;
      break;
    case CMD_CARD_DETECT:
      cardIO_Selected = res->count != 0;
      break;
    case CMD_STOP_POLLING:
    case CMD_CARD_SELECT:
    case CMD_MIFARE_AUTHORIZE_A:
    case CMD_MIFARE_AUTHORIZE_B:
    case CMD_MIFARE_READ:
    case CMD_FELICA_THROUGH:
      break;
    default:
      return; // LED traffic and status queries must not keep a card reserved.
  }
  cardIO_IdleMs = 0;
}

// 通知 Card IO 数据已准备好
void CDC_CARD_IO_SendDataReady()
{
  if (PN532_UART_DIRECT == 0 && cardIO_RequestPending) {
    cardIO_SendDataReady_Flag = 1;
  }
}

// 发送准备好的 Card IO 数据
void CDC_CARD_IO_SendData()
{
  AIME_Response *res = (AIME_Response *)cdc_card_io.Res_PacketBuf;

  uint8_t checksum, i;

  cardIO_SendDataReady_Flag = 0;
  cardIO_RequestPending = 0;
  CDC_CARD_IO_TrackSession(res);

  res->frame_len = 6 + res->payload_len;
  checksum       = 0;
  for (i = 0; i < res->frame_len; i++) {
    checksum += res->buffer[i];
  }
  res->buffer[res->frame_len] = checksum;

  CDC_CARD_IO_PutChar(0xE0);
  for (i = 0; i <= res->frame_len; i++) {
    if (res->buffer[i] == 0xE0 || res->buffer[i] == 0xD0) {
      CDC_CARD_IO_PutChar(0xD0);
      CDC_CARD_IO_PutChar(res->buffer[i] - 1);
    } else {
      CDC_CARD_IO_PutChar(res->buffer[i]);
    }
  }
}

static void CDC_CARD_IO_Release(void)
{
  cardIO_Scanning = 0;
  cardIO_Selected = 0;
  PN532_setRFField(0, 0);
}

static uint8_t CDC_CardPayloadValid(const AIME_Request *req)
{
  switch (req->cmd) {
    case CMD_MIFARE_KEY_SET_A:
    case CMD_MIFARE_KEY_SET_B:
      return req->payload_len >= sizeof(req->key);
    case CMD_MIFARE_READ:
    case CMD_MIFARE_AUTHORIZE_A:
    case CMD_MIFARE_AUTHORIZE_B:
      return req->payload_len >= sizeof(req->uid) + 1;
    case CMD_FELICA_THROUGH:
      return req->payload_len >= 10 && req->encap_len == req->payload_len - 8;
    default:
      return 1;
  }
}

// Card IO 处理函数
void CDC_CARD_IO_Handler(uint8_t checksum_ok)
{
  static uint8_t mifare_key_A[6];
  static uint8_t mifare_key_B[6];

  AIME_Request *req  = (AIME_Request *)cdc_card_io.Req_PacketBuf;
  AIME_Response *res = (AIME_Response *)cdc_card_io.Res_PacketBuf;
  memset(res, 0x00, 128); // Clear resPackect

  res->addr        = req->addr;
  res->seq_no      = req->seq_no;
  res->cmd         = req->cmd;
  res->frame_len   = 6;
  res->status      = STATUS_OK;
  res->payload_len = 0;
  if (!checksum_ok) {
    res->status = STATUS_SUM_ERROR;
    CDC_CARD_IO_SendDataReady();
    return;
  }
  if (!CDC_CardPayloadValid(req)) {
    res->status = STATUS_INVALID_DATA;
    CDC_CARD_IO_SendDataReady();
    return;
  }

  switch (req->cmd) {
    /**
     * @brief 下列状态是阻塞式处理，这里仅对PN532的发送进行处理
     */
    // 初始化
    case CMD_TO_NORMAL_MODE:
      cardIO_NormalMode = 1;
      res->status = STATUS_OK;
      LED_RGB_SetPort(LED_RGB_PORT_UART, 0xFF, 0xFF, 0xFF);
      // fall through
    case CMD_RESET:
    case CMD_CARD_HALT:
      if (cardIO_Scanning || cardIO_Selected) CDC_CARD_IO_Release();
      else CDC_CARD_IO_SendDataReady();
      break;
    // 获取固件版本信息
    case CMD_GET_FW_VERSION:
#if CARD_READER_RATE == CARD_READER_RATE_HI
      memcpy(res->version, CARD_READER_FW_VERSION_HIRATE, sizeof(CARD_READER_FW_VERSION_HIRATE) - 1);
      res->payload_len = sizeof(CARD_READER_FW_VERSION_HIRATE) - 1;
      res->frame_len   = 6 + res->payload_len;
#elif CARD_READER_RATE == CARD_READER_RATE_LOW
      memcpy(res->version, CARD_READER_FW_VERSION_LOWRATE, sizeof(CARD_READER_FW_VERSION_LOWRATE) - 1);
      res->payload_len = sizeof(CARD_READER_FW_VERSION_LOWRATE) - 1;
      res->frame_len   = 6 + res->payload_len;
#endif
      CDC_CARD_IO_SendDataReady();
      break;
    // 获取硬件版本信息
    case CMD_GET_HW_VERSION:
#if CARD_READER_RATE == CARD_READER_RATE_HI
      memcpy(res->version, CARD_READER_VERSION_HIRATE, sizeof(CARD_READER_VERSION_HIRATE) - 1);
      res->payload_len = sizeof(CARD_READER_VERSION_HIRATE) - 1;
      res->frame_len   = 6 + res->payload_len;
#elif CARD_READER_RATE == CARD_READER_RATE_LOW
      memcpy(res->version, CARD_READER_VERSION_LOWRATE, sizeof(CARD_READER_VERSION_LOWRATE) - 1);
      res->payload_len = sizeof(CARD_READER_VERSION_LOWRATE) - 1;
      res->frame_len   = 6 + res->payload_len;
#endif
      CDC_CARD_IO_SendDataReady();
      break;
    // 获取设备信息
    case CMD_EXT_BOARD_INFO:
#if CARD_READER_RATE == CARD_READER_RATE_HI
      memcpy(res->info_payload, CARD_READER_EXTRA_INFO_HIRATE, sizeof(CARD_READER_EXTRA_INFO_HIRATE) - 1);
      res->payload_len = sizeof(CARD_READER_EXTRA_INFO_HIRATE) - 1;
      res->frame_len   = 6 + res->payload_len;
#elif CARD_READER_RATE == CARD_READER_RATE_LOW
      memcpy(res->info_payload, CARD_READER_EXTRA_INFO_LOWRATE, sizeof(CARD_READER_EXTRA_INFO_LOWRATE) - 1);
      res->payload_len = sizeof(CARD_READER_EXTRA_INFO_LOWRATE) - 1;
      res->frame_len   = 6 + res->payload_len;
#endif
      CDC_CARD_IO_SendDataReady();
      break;
    case CMD_EXT_BOARD_STATUS:
      if (cardIO_NormalMode) {
        res->payload_len = sizeof(CARD_READER_VERSION_HIRATE) - 1;
        memcpy(res->version, CARD_READER_VERSION_HIRATE, res->payload_len);
      } else {
        res->payload_len = sizeof(cardReaderStartupInfo) - 1;
        memcpy(res->version, cardReaderStartupInfo, res->payload_len);
      }
      CDC_CARD_IO_SendDataReady();
      break;
    case CMD_EXT_FIRM_SUM:
      if (cardIO_NormalMode) {
        res->info_payload[0] = 0x00;
        res->info_payload[1] = 0x01;
        res->payload_len = 2;
      }
      CDC_CARD_IO_SendDataReady();
      break;
    // 设置Mifrare卡密钥B
    case CMD_MIFARE_KEY_SET_B:
      memcpy(mifare_key_B, req->key, 6);
      CDC_CARD_IO_SendDataReady();
      break;
    // 设置Mifare卡密钥A
    case CMD_MIFARE_KEY_SET_A:
      memcpy(mifare_key_A, req->key, 6);
      CDC_CARD_IO_SendDataReady();
      break;
    // The game sends these reader light commands without reading a reply.
    case CMD_EXT_BOARD_SET_LED:
    case CMD_EXT_BOARD_SET_LED_RGB:
    case CMD_EXT_BOARD_SET_LED_RGB_DIRECT:
      if (req->cmd == CMD_EXT_BOARD_SET_LED_RGB && req->payload_len == sizeof(req->color_payload)) {
        LED_RGB_SetPort(LED_RGB_PORT_UART, req->color_payload[0], req->color_payload[1], req->color_payload[2]);
      }
      cardIO_RequestPending = 0;
      break;
    // 设置为默认模式(Not Sure)
    case CMD_EXT_TO_NORMAL_MODE:
      CDC_CARD_IO_SendDataReady();
      break;
    // Keep this request pending until PN532 confirms the RF field change.
    case CMD_START_POLLING:
      cardIO_Scanning = cardIO_Selected = 0;
      PN532_setRFField(0, 1);
      break;
    case CMD_STOP_POLLING:
      cardIO_Scanning = 0;
      if (cardIO_Selected) CDC_CARD_IO_SendDataReady();
      else CDC_CARD_IO_Release();
      break;
    // 发送16进制数据
    case CMD_SEND_HEX_DATA:
      res->status = STATUS_COMP_DUMMY_3RD;
      CDC_CARD_IO_SendDataReady();
      break;
    /**
     * @brief 下列状态是非阻塞式处理，这里仅对PN532的发送进行处理
     */
    // 检测卡片
    case CMD_CARD_DETECT:
      cardIO_Selected = 0;
      PN532_Polling();
      break;
    // 读取Mifare卡片
    case CMD_MIFARE_READ:
      if (FelicaInject_EmulateMifareRead(req->block_no, res->block)) {
        res->payload_len = sizeof(res->block);
        res->frame_len += res->payload_len;
        CDC_CARD_IO_SendDataReady();
      } else {
        PN532_mifareclassic_ReadDataBlock(req->block_no, res->block);
      }
      break;
    // 读取Felica卡片
    case CMD_FELICA_THROUGH:
      PN532_felica_through();
      break;
    // 验证Mifare卡片密钥B
    case CMD_MIFARE_AUTHORIZE_B:
      if (FelicaInject_EmulateMifareAuth(req->uid)) {
        CDC_CARD_IO_SendDataReady();
      } else {
        PN532_mifareclassic_AuthenticateBlock(req->uid, 4, req->block_no, 1, mifare_key_B);
      }
      break;
    // 验证Mifare卡片密钥A
    case CMD_MIFARE_AUTHORIZE_A:
      if (FelicaInject_EmulateMifareAuth(req->uid)) {
        CDC_CARD_IO_SendDataReady();
      } else {
        PN532_mifareclassic_AuthenticateBlock(req->uid, 4, req->block_no, 0, mifare_key_A);
      }
      break;
    /**
     * @brief 其他未定义命令，阻塞式
     */
    // 其他未明行为
    default:
      // memcpy(cardIO_ResponseStringBuf, res->buffer, 128); // 原地memcpy，无意义
      CDC_CARD_IO_SendDataReady();
      break;
  }
  Sleep_Alive();
}

// LED IO CDC 数据读取
void CDC_LED_IO_UART_Poll()
{
  uint8_t cur_byte;
  static uint8_t checksum  = 0;
  static uint8_t prev_byte = 0;
  IO_Packet *packect       = (IO_Packet *)cdc_led_io.Req_PacketBuf;

  while (cdc_led_io.Rx_Pending) {
    cur_byte = cdc_led_io.Rx_PendingBuf[cdc_led_io.Rx_CurPos];
    if (cur_byte == 0xE0) {
      checksum                 = 0x20;
      cdc_led_io.Req_PacketPos = 0;
      packect->length          = 0xFF;
    } else if (prev_byte == 0xD0) {
      cur_byte++;
    } else if (cur_byte == 0xD0) {
      prev_byte = 0xD0;
      cdc_led_io.Rx_Pending--;
      cdc_led_io.Rx_CurPos++;
      if (cdc_led_io.Rx_Pending == 0) {
        SetEPRxValid(CDC_LED_IO_EP);
      }
      continue;
    }

    if (cdc_led_io.Req_PacketPos > 4 && cdc_led_io.Req_PacketPos - 4 == packect->length) {
      if (checksum == cur_byte) {
        if (packect->request.command != CMD_EXT_BOARD_SET_LED_RGB_DIRECT) {
          // Keep the checksum pending until a complete reply fits.
          int space = cdc_led_io.PutCharBuff_First - cdc_led_io.PutCharBuff_Last;
          if (space <= 0) space += cdc_led_io.PutCharBuff_Len;
          if (cdc_led_io.Tx_Full || space < LED_MAX_REPLY_SIZE) return;
        }
        CDC_LED_IO_Handler();
      } else {
        // checksum error
      }

      cdc_led_io.Req_PacketPos = 0;
      checksum                 = 0;
      prev_byte                = 0;
      cdc_led_io.Rx_Pending--;
      cdc_led_io.Rx_CurPos++;
      if (cdc_led_io.Rx_Pending == 0) {
        SetEPRxValid(CDC_LED_IO_EP);
      }
      continue;
    }

    cdc_led_io.Req_PacketBuf[cdc_led_io.Req_PacketPos++] = cur_byte;
    checksum += cur_byte;

    cdc_led_io.Rx_Pending--;
    cdc_led_io.Rx_CurPos++;

    prev_byte = cur_byte;
    if (prev_byte == 0xD0) {
      prev_byte = 0;
    }

    if (cdc_led_io.Rx_Pending == 0) {
      SetEPRxValid(CDC_LED_IO_EP);
    }
  }
}

// Card IO CDC 数据读取
void CDC_CARD_IO_UART_Poll()
{
  if (PN532_UART_DIRECT != 0) {
    if (!cdc_card_io.Rx_Pending) return;
    uint8_t dat;
    while (cdc_card_io.Rx_Pending) {
      dat = cdc_card_io.Rx_PendingBuf[cdc_card_io.Rx_CurPos];
      USART_SendData(USART1, dat);
      // CDC_CARD_IO_PutChar(dat);
      while (USART_GetFlagStatus(USART1, USART_FLAG_TXE) == RESET);
      cdc_card_io.Rx_CurPos++;
      cdc_card_io.Rx_Pending--;
    }
    SetEPRxValid(CDC_CARD_IO_EP);
    return;
  }
  static uint8_t cardChecksum, cardEscape, cardInFrame;
  AIME_Request *req = (AIME_Request *)cdc_card_io.Req_PacketBuf;
  while (cdc_card_io.Rx_Pending && !cardIO_RequestPending && PN532_CanAcceptRequest()) {
    uint8_t byte = cdc_card_io.Rx_PendingBuf[cdc_card_io.Rx_CurPos++];
    if (--cdc_card_io.Rx_Pending == 0) SetEPRxValid(CDC_CARD_IO_EP);
#if PN532_UART_FORWARD == 1
    CDC_LED_IO_PutChar(byte);
#endif
    if (byte == 0xE0) {
      cardInFrame = 1;
      cardEscape = cardChecksum = cdc_card_io.Req_PacketPos = 0;
      continue;
    }
    if (!cardInFrame) continue;
    if (cardEscape) {
      cardEscape = 0;
      if (byte != 0xCF && byte != 0xDF) {
        cardInFrame = 0;
        continue;
      }
      byte++;
    } else if (byte == 0xD0) {
      cardEscape = 1;
      continue;
    }

    uint8_t pos = cdc_card_io.Req_PacketPos;
    if (pos == 0 && (byte < 5 || byte > sizeof(cardIO_PacketBuf))) {
      cardInFrame = 0;
      continue;
    }
    if (pos && pos == req->frame_len) {
      cardInFrame = 0;
      if (req->payload_len == pos - 5) {
        cardIO_RequestPending = 1;
        CDC_CARD_IO_Handler(cardChecksum == byte);
      }
      continue;
    }
    req->buffer[pos] = byte;
    cdc_card_io.Req_PacketPos++;
    cardChecksum += byte;
  }
}

void CDC_UART_Poll()
{
  CDC_LED_IO_UART_Poll();
  CDC_CARD_IO_UART_Poll();
}

void CDC_USB_Poll()
{
  CDC_IO_USB_Poll(&cdc_led_io);
  CDC_IO_USB_Poll(&cdc_card_io);
}

// CDC 数据轮询
void CDC_Poll()
{
  CDC_UART_Poll();
  CDC_USB_Poll();
}

// CDC 状态机检查
void CDC_States()
{
  if (cardIO_SendDataReady_Flag && !cdc_card_io.Tx_Full &&
      cdc_card_io.PutCharBuff_First == cdc_card_io.PutCharBuff_Last) {
    CDC_CARD_IO_SendData();
  }
}

// CDC 定时检查，需注册全局定时器
void CDC_Check()
{
  CDC_Poll();
  CDC_States();

  // No request owns the idle RF shutdown, so its completion sends no CDC reply.
  if ((cardIO_Scanning || cardIO_Selected) && !cardIO_RequestPending &&
      !PN532_UART_DIRECT && PN532_CanAcceptRequest()) {
    cardIO_IdleMs += CDC_CHECK_MS;
    if (cardIO_IdleMs >= CARD_SESSION_IDLE_MS || bDeviceState != CONFIGURED) {
      CDC_CARD_IO_Release();
    }
  }
}
