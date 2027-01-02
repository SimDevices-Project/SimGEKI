#include "pn532.h"
#include "timeout.h"
#include "pn532_uart.h"
#include "cdc.h"
#include "comio.h"
#include "felica-inject.h"
#if PN532_DIAG_LED
#include "led.h"
#endif
#include <stddef.h>
#include <string.h>
#include <stdio.h>

extern CDC_Struct cdc_card_io;

typedef struct {
  uint8_t option_status;
  uint8_t command_status;
  uint8_t parameter;
  uint8_t failure_timer_id;
  uint8_t initializing;
  uint8_t init_got_response;
  uint8_t prefer_mifare;
  uint8_t poll_fallback;
  uint8_t inlisted_tag;
  uint8_t felica_idm[8];
  uint8_t felica_pmm[8];
  uint8_t felica_system_code[2];
} PN532_State;

enum {
  FelicaPolling                 = 0x00,
  Felica_reqResponce            = 0x04,
  FelicaReadWithoutEncryptData  = 0x06,
  FelicaWriteWithoutEncryptData = 0x08,
  Felica_reqSysCode             = 0x0C,
  FelicaActive2                 = 0xA4,
};

static PN532_State pn532_state = {
    .failure_timer_id = 0xFF,
};

#ifdef PN532_INTERFACE_UART
#define INTR(fun) (PN532_UART.fun)
#endif

static void PN532_Failed(void);
static void PN532_SendErrorResponse(RES_STATUS error_status);
static void PN532_CheckInitPassthrough(void);

static AIME_Request *PN532_GetRequest(void)
{
  return (AIME_Request *)cdc_card_io.Req_PacketBuf;
}

static AIME_Response *PN532_GetResponse(void)
{
  return (AIME_Response *)cdc_card_io.Res_PacketBuf;
}

static void PN532_ClearFailureTimer(void)
{
  if (pn532_state.failure_timer_id != 0xFF) {
    clearTimeout(pn532_state.failure_timer_id);
    pn532_state.failure_timer_id = 0xFF;
  }
}

static uint8_t PN532_BeginCommand(enum PN532_cmd cmd, uint16_t timeout)
{
  PN532_ClearFailureTimer();
  pn532_state.option_status    = PN532_WAITING_FOR_ACK;
  pn532_state.command_status   = cmd;
  pn532_state.failure_timer_id = setTimeout(PN532_Failed, timeout);
  if (pn532_state.failure_timer_id != 0xFF) return 1;

  // Never leave a CDC request waiting on UART without a timeout.
  pn532_state.option_status = PN532_STANDBY;
  if (!pn532_state.initializing) PN532_SendErrorResponse(STATUS_INTERNAL_ERROR);
  return 0;
}

static void PN532_ImmediateFailure(enum PN532_cmd cmd)
{
  PN532_ClearFailureTimer();
  pn532_state.option_status    = PN532_ERROR;
  pn532_state.command_status   = cmd;
  pn532_state.failure_timer_id = setTimeout(PN532_Failed, 0);
  if (pn532_state.failure_timer_id == 0xFF) PN532_Failed();
}

static void PN532_MarkSuccess(void)
{
  pn532_state.option_status = PN532_SUCCESS;
  PN532_ClearFailureTimer();
}

uint8_t PN532_CanAcceptRequest(void)
{
  return !pn532_state.initializing && pn532_state.failure_timer_id == 0xFF;
}

static void res_init_s(uint8_t payload_len, AIME_Request *req, AIME_Response *res)
{
  res->frame_len   = 6 + payload_len;
  res->addr        = req->addr;
  res->seq_no      = req->seq_no;
  res->cmd         = req->cmd;
  res->status      = STATUS_OK;
  res->payload_len = payload_len;
}

static void res_init(uint8_t payload_len)
{
  AIME_Response *res = PN532_GetResponse();
  AIME_Request *req  = PN532_GetRequest();
  return res_init_s(payload_len, req, res);
}

/**
 * @brief 发送错误响应并清理状态机
 * @note  用于处理UART收到意外/无效数据时，确保：
 *        1. 状态机被清理，避免残留数据在下次命令时被误上传
 *        2. 主机收到明确的错误状态反馈
 *        3. 清除超时定时器，防止状态卡死
 * @param error_status 错误状态码 (如 STATUS_INVALID_DATA, STATUS_CARD_ERROR)
 */
static void PN532_SendErrorResponse(RES_STATUS error_status)
{
  AIME_Response *res = PN532_GetResponse();
  AIME_Request *req  = PN532_GetRequest();
  if (pn532_state.command_status == PN532_FELICA_READ && FelicaInject_IsProbing()) {
    FelicaInject_FinishFelicaProbe(NULL);
    res_init_s(FelicaInject_FillPollResponse(res, pn532_state.felica_idm, pn532_state.felica_pmm), req, res);
    pn532_state.option_status = PN532_STANDBY;
    PN532_ClearFailureTimer();
    CDC_CARD_IO_SendDataReady();
    return;
  }
  res_init_s(0, req, res);
  res->status               = error_status;
  pn532_state.option_status = PN532_STANDBY;
  PN532_ClearFailureTimer();
  CDC_CARD_IO_SendDataReady();
}

static void PN532_StartProbe(uint8_t mifare)
{
  if (mifare) {
    PN532_readPassiveTargetID(PN532_MIFARE_ISO14443A, PN532_TIMEOUT_VAL);
  } else {
    PN532_felica_Polling(0xFFFF, 0x01, PN532_TIMEOUT_VAL);
  }
}

static void PN532_ClearTarget(void)
{
  FelicaInject_Reset();
  pn532_state.inlisted_tag = 0;
}

void PN532_Polling(void)
{
  PN532_ClearTarget();
  pn532_state.poll_fallback = 1;
  PN532_StartProbe(pn532_state.prefer_mifare);
}

// A valid NbTg=0 only rules out the technology just probed. Keep the
// original 0x42 pending until the other technology has also been checked.
static void PN532_NoTarget(void)
{
  if (pn532_state.poll_fallback) {
    pn532_state.poll_fallback = 0;
    PN532_StartProbe(!pn532_state.prefer_mifare);
    return;
  }
  res_init(1);
  PN532_GetResponse()->count = 0;
  CDC_CARD_IO_SendDataReady();
}

/**************************************************************************/
/*!
    @brief  Process timeout error
    处理通信超时错误
*/
/**************************************************************************/

static void PN532_Failed(void)
{
  pn532_state.failure_timer_id = 0xFF;
  AIME_Response *res = PN532_GetResponse();

  if (pn532_state.option_status == PN532_SUCCESS) {
    pn532_state.option_status = PN532_STANDBY;
    return;
  }
  pn532_state.option_status = PN532_ERROR;
  switch (pn532_state.command_status) {
    case PN532_SAMCONFIG:
    case PN532_GET_VERSION:
    case PN532_SET_PASSIVE_ACTIVATION_RETRIES:
      // Startup probes have no CDC owner.
      break;
    case PN532_SET_RFFIELD:
      PN532_SendErrorResponse(STATUS_CARD_ERROR);
      break;
    case PN532_READ_PASSIVE_TARGET_ID:
    case PN532_FELICA_POLLING:
      pn532_state.poll_fallback = 0;
      res_init(1);
      res->count = 0;
      CDC_CARD_IO_SendDataReady();
      break;
    case PN532_MIFARE_AUTHENTICATE_BLOCK:
      res_init(0);
      res->status = STATUS_CARD_ERROR;
      CDC_CARD_IO_SendDataReady();
      break;
    case PN532_MIFARE_READ_BLOCK:
      res_init(0);
      res->status = STATUS_CARD_ERROR;
      CDC_CARD_IO_SendDataReady();
      break;
    case PN532_FELICA_READ:
      if (FelicaInject_IsProbing()) {
        FelicaInject_FinishFelicaProbe(NULL);
        res_init(FelicaInject_FillPollResponse(res, pn532_state.felica_idm, pn532_state.felica_pmm));
        CDC_CARD_IO_SendDataReady();
        break;
      }
      PN532_SendErrorResponse(STATUS_CARD_ERROR);
      break;
    case PN532_FELICA_WRITE:
      res_init(0x0C);
      res->RW_status[0] = 0;
      res->RW_status[1] = 0;
      res->status       = STATUS_CARD_ERROR;
      CDC_CARD_IO_SendDataReady();
      break;
    default:
      res_init(0);
      res->status = STATUS_INVALID_COMMAND;
      CDC_CARD_IO_SendDataReady();
      break;
  }
}

/**************************************************************************/
/*!
    @brief  Checks if PN532 initialization got no UART response, and if so,
            switches UART to direct passthrough mode (CDC CARD IO).
            Called 3 seconds after PN532_Init().
*/
/**************************************************************************/
static void PN532_CheckInitPassthrough(void)
{
  if (!pn532_state.initializing) return;
  PN532_ClearFailureTimer();
  pn532_state.option_status = PN532_STANDBY;
  pn532_state.initializing = 0;
  if (!pn532_state.init_got_response) {
    PN532_UART_EnablePassthrough();
  }
}

#if PN532_DIAG_LED
static void PN532_DiagLED(void)
{
  if (PN532_UART_DIRECT == 0 && pn532_state.init_got_response) {
    LED_RGB_SetPort(LED_RGB_PORT_UART, 0x00, 0xFF, 0x00);
  }else {
    LED_RGB_SetPort(LED_RGB_PORT_UART, 0xFF, 0x00, 0x00);
  }
}
#endif

/**************************************************************************/
/*!
    @brief  Process UART data
*/
/**************************************************************************/

static int16_t readResponse(uint8_t *buf, uint8_t len, uint8_t command)
{
  if (len < 9) {
    return PN532_NO_SPACE;
  }
  if (0 != buf[0] || 0 != buf[1] || 0xFF != buf[2]) {
    // Preamble error
    return PN532_INVALID_FRAME;
  }
  uint8_t lenth_chk = buf[3] + buf[4];
  if (lenth_chk || buf[3] < 2) {
    // Length error
    return PN532_INVALID_FRAME;
  }
  buf[3] -= 2;
  if (buf[3] + 9 > len) {
    return PN532_NO_SPACE;
  }

  /** receive command byte */
  uint8_t cmd = command + 1; // response command

  if (PN532_PN532TOHOST != buf[5] || cmd != buf[6]) {
    // Command error
    return PN532_INVALID_FRAME;
  }

  uint8_t sum = PN532_PN532TOHOST + cmd;
  for (uint8_t i = 0; i < buf[3]; i++) {
    sum += buf[i + 7];
  }
  if ((uint8_t)(sum + buf[7 + buf[3]]) != 0 || buf[8 + buf[3]] != 0) {
    return PN532_INVALID_FRAME;
  }
  return buf[3];
}
/**************************************************************************/
/*!
    @brief  Polling for uart response
*/
/**************************************************************************/
void PN532_Check()
{
  AIME_Request *req  = PN532_GetRequest();
  AIME_Response *res = PN532_GetResponse();

  // printf("uart check");
#ifdef PN532_INTERFACE_UART
  static uint8_t buffer[128];
  static uint8_t size = 0;
  size                = 0;
  INTR(getResponse)(buffer, &size);
  if (size == 0) {
    return;
  }
  if (pn532_state.option_status == PN532_WAITING_FOR_ACK) {
    pn532_state.option_status = PN532_WAITING_FOR_RESPONSE;
    if (size >= 6 && (buffer[0] == 0) && (buffer[1] == 0) && (buffer[2] == 0xff) && (buffer[3] == 0) && (buffer[4] == 0xff) && (buffer[5] == 0)) {
      memmove(buffer, buffer + 6, size - 6);
      size -= 6;
    }
  }
  if (size == 0) {
    return;
  }
  if (pn532_state.option_status == PN532_WAITING_FOR_RESPONSE) {
    int16_t status;

    // Startup commands have no host request. Only card operations produce an Aime response.
    switch (pn532_state.command_status) {
      case PN532_SAMCONFIG:
        if (readResponse(buffer, size, PN532_COMMAND_SAMCONFIGURATION) >= 0) {
          PN532_MarkSuccess();
          pn532_state.init_got_response = 1;
          pn532_state.initializing = 0;
        }
        break;
      case PN532_GET_VERSION:
        if (readResponse(buffer, size, PN532_COMMAND_GETFIRMWAREVERSION) == 4) {
          PN532_MarkSuccess();
          pn532_state.init_got_response = 1;
        }
        break;
      case PN532_SET_PASSIVE_ACTIVATION_RETRIES:
        if (readResponse(buffer, size, PN532_COMMAND_RFCONFIGURATION) >= 0) {
          PN532_MarkSuccess();
          pn532_state.init_got_response = 1;
        }
        break;
      case PN532_SET_RFFIELD:
        if (readResponse(buffer, size, PN532_COMMAND_RFCONFIGURATION) == 0) {
          PN532_MarkSuccess();
          res_init(0);
          CDC_CARD_IO_SendDataReady();
        } else {
          PN532_SendErrorResponse(STATUS_CARD_ERROR);
        }
        break;
      case PN532_READ_PASSIVE_TARGET_ID:
        if (readResponse(buffer, size, PN532_COMMAND_INLISTPASSIVETARGET) >= 1) {
          PN532_MarkSuccess();
          if (buffer[7] == 0) {
            PN532_NoTarget();
            break;
          }
          if (buffer[3] < 6) {
            PN532_SendErrorResponse(STATUS_INVALID_DATA);
            break;
          }
          res_init(0x07);
          res->id_len = buffer[5 + 7];
          if (res->id_len != sizeof(res->mifare_uid) || buffer[3] < 6 + res->id_len) {
            PN532_SendErrorResponse(STATUS_INVALID_DATA);
            break;
          }
          for (uint8_t i = 0; i < buffer[5 + 7]; i++) {
            res->mifare_uid[i] = buffer[6 + i + 7];
          }
          res->count = 1;
          res->type  = 0x10;
          pn532_state.prefer_mifare = 1;
          pn532_state.poll_fallback = 0;
          CDC_CARD_IO_SendDataReady();
        } else {
          // 协议帧无效(干扰数据导致)，发送错误响应并清理状态
          PN532_SendErrorResponse(STATUS_CARD_ERROR);
        }
        break;
      case PN532_MIFARE_AUTHENTICATE_BLOCK:
        if (readResponse(buffer, size, PN532_COMMAND_INDATAEXCHANGE) >= 1) {
          if (buffer[7] == 0x00) {
            PN532_MarkSuccess();
            res_init(0);
            CDC_CARD_IO_SendDataReady();
          } else {
            // PN532返回认证失败状态，发送错误响应并清理状态
            PN532_SendErrorResponse(STATUS_CARD_ERROR);
          }
        } else {
          // 协议帧无效，发送错误响应并清理状态
          PN532_SendErrorResponse(STATUS_INVALID_DATA);
        }
        break;
      case PN532_MIFARE_READ_BLOCK:
        if (readResponse(buffer, size, PN532_COMMAND_INDATAEXCHANGE) >= 17) {
          if (buffer[7] == 0x00) {
            PN532_MarkSuccess();
            res_init(0x10);
            memcpy(res->block, &buffer[8], 16);
            CDC_CARD_IO_SendDataReady();
          } else {
            // PN532返回读取失败状态，发送错误响应并清理状态
            PN532_SendErrorResponse(STATUS_CARD_ERROR);
          }
        } else {
          // 协议帧无效，发送错误响应并清理状态
          PN532_SendErrorResponse(STATUS_INVALID_DATA);
        }
        break;
      case PN532_FELICA_POLLING:
        if (readResponse(buffer, size, PN532_COMMAND_INLISTPASSIVETARGET) >= 1) {
          if (buffer[7] == 0) {
            PN532_MarkSuccess();
            PN532_NoTarget();
            break;
          }
          if (buffer[7] != 1 || buffer[3] < 3) {
            // 检测到异常数量的目标，发送错误响应并清理状态
            PN532_SendErrorResponse(STATUS_CARD_ERROR);
            break;
          }
          uint8_t responseLength   = buffer[7 + 2];
          if ((responseLength != 18 && responseLength != 20) || buffer[3] < 2 + responseLength) {
            // 响应长度异常，发送错误响应并清理状态
            PN532_SendErrorResponse(STATUS_INVALID_DATA);
            break;
          }
          PN532_MarkSuccess();
          pn532_state.prefer_mifare = 0;
          pn532_state.poll_fallback = 0;
          pn532_state.inlisted_tag = buffer[7 + 1];
          for (uint8_t i = 0; i < 8; ++i) {
            res->IDm[i] = buffer[7 + 4 + i];
            res->PMm[i] = buffer[7 + 12 + i];
          }
          memcpy(pn532_state.felica_pmm, res->PMm, 8);
          memcpy(pn532_state.felica_idm, res->IDm, 8);
          if (responseLength == 20) {
            pn532_state.felica_system_code[0] = buffer[7 + 20];
            pn532_state.felica_system_code[1] = buffer[7 + 21];
          } else {
            pn532_state.felica_system_code[0] = 0;
            pn532_state.felica_system_code[1] = 0;
          }
          if (FelicaInject_BeginFelicaProbe(pn532_state.felica_idm, pn532_state.felica_system_code)) {
            uint16_t service_code = 0x000B;
            uint16_t block_list = 0x8000;
            PN532_felica_ReadWithoutEncryption(1, &service_code, 1, &block_list, res->blockData);
            break;
          }
          res_init(FelicaInject_FillPollResponse(res, pn532_state.felica_idm, pn532_state.felica_pmm));
          CDC_CARD_IO_SendDataReady();
        } else {
          // 协议帧无效，发送错误响应并清理状态
          PN532_SendErrorResponse(STATUS_CARD_ERROR);
        }
        break;
      case PN532_FELICA_READ:
        status = readResponse(buffer, size, PN532_COMMAND_INDATAEXCHANGE);
        if (status >= 13) {
          if ((buffer[7] & 0x3F) != 0) {
            // FeliCa状态码指示错误，发送错误响应并清理状态
            PN532_SendErrorResponse(STATUS_CARD_ERROR);
            break;
          }
          if ((status - 2) != buffer[8] - 1) {
            // 响应长度校验失败，发送错误响应并清理状态
            PN532_SendErrorResponse(STATUS_INVALID_DATA);
            break;
          }
          if ((buffer[8] - 1) != 12 + 16 * pn532_state.parameter) {
            // 数据长度不匹配预期，发送错误响应并清理状态
            PN532_SendErrorResponse(STATUS_INVALID_DATA);
            break;
          }
          if (buffer[9 + 9] != 0 || buffer[9 + 10] != 0) {
            // FeliCa读命令失败，发送错误响应并清理状态
            PN532_SendErrorResponse(STATUS_CARD_ERROR);
            break;
          }
          PN532_MarkSuccess();
          uint8_t k = 9 + 12;
          for (uint8_t i = 0; i < pn532_state.parameter; i++) {
            for (uint8_t j = 0; j < 16; j++) {
              res->blockData[i][j] = buffer[k++];
            }
          }
          if (FelicaInject_IsProbing()) {
            FelicaInject_FinishFelicaProbe(res->blockData[0]);
            res_init(FelicaInject_FillPollResponse(res, pn532_state.felica_idm, pn532_state.felica_pmm));
            CDC_CARD_IO_SendDataReady();
            break;
          }
          res->RW_status[0] = 0;
          res->RW_status[1] = 0;
          res->numBlock     = req->numBlock;
          res_init(0x0D + req->numBlock * 16);
          res->encap_len = 0x0D + req->numBlock * 16;
          CDC_CARD_IO_SendDataReady();
        } else {
          // 协议帧无效，发送错误响应并清理状态
          PN532_SendErrorResponse(STATUS_INVALID_DATA);
        }
        break;
      case PN532_FELICA_WRITE:
        status = readResponse(buffer, size, PN532_COMMAND_INDATAEXCHANGE);
        if (status < 0) {
          // 协议帧无效，发送错误响应并清理状态
          PN532_SendErrorResponse(STATUS_INVALID_DATA);
          break;
        }
        PN532_MarkSuccess();
        res_init(0x0C);
        res->RW_status[0] = 0;
        res->RW_status[1] = 0;
        res->encap_len    = res->payload_len;
        CDC_CARD_IO_SendDataReady();
        break;
      default:
        break;
    }
  }
#endif
}

void PN532_felica_through()
{
  AIME_Request *req  = PN532_GetRequest();
  AIME_Response *res = PN532_GetResponse();

  // Cached replies and physical exchanges must refer to the same live target.
  if (!pn532_state.inlisted_tag ||
      memcmp(req->encap_IDm, pn532_state.felica_idm, sizeof(req->encap_IDm)) != 0) {
    PN532_SendErrorResponse(STATUS_CARD_ERROR);
    return;
  }
  memcpy(res->encap_IDm, pn532_state.felica_idm, sizeof(res->encap_IDm));

  uint8_t code    = req->encap_code;
  res->encap_code = code + 1;
  switch (code) {
    case FelicaPolling:
      if (req->encap_len != 6) {
        PN532_SendErrorResponse(STATUS_INVALID_DATA);
        return;
      }
      memcpy(res->poll_PMm, pn532_state.felica_pmm, sizeof(res->poll_PMm));
      res_init(req->poll_requestCode == 0 ? 0x12 : 0x14);
      if (req->poll_requestCode != 0) {
        memcpy(res->poll_system_code, pn532_state.felica_system_code, sizeof(res->poll_system_code));
      }
      break;
    case Felica_reqSysCode:
      res_init(0x0D);
      res->felica_payload[0] = 0x01;
      res->felica_payload[1] = pn532_state.felica_system_code[0];
      res->felica_payload[2] = pn532_state.felica_system_code[1];
      // res->poll_system_code[0] = 0x88;
      // res->poll_system_code[1] = 0xb4;
      break;
    case FelicaActive2: {
      res_init(0x0B);
      res->felica_payload[0] = 0x00;
      break;
    }
    case FelicaReadWithoutEncryptData: {
      if (5u + req->payload_len < offsetof(AIME_Request, blockList) ||
          req->numService != 1 || req->numBlock == 0 || req->numBlock > 4 ||
          offsetof(AIME_Request, blockList) + req->numBlock * 2 > 5u + req->payload_len) {
        PN532_SendErrorResponse(STATUS_INVALID_DATA);
        return;
      }
#if PN532_DISABLE_FELICA_CHECK == 0
      uint16_t serviceCodeList = req->serviceCodeList[1] << 8 | req->serviceCodeList[0];
      uint16_t blockList[4];
      for (uint8_t i = 0; i < req->numBlock; i++) {
        blockList[i] = (uint16_t)(req->blockList[i][0] << 8 | req->blockList[i][1]);
      }
#endif
#if PN532_DISABLE_FELICA_CHECK == 0
      PN532_felica_ReadWithoutEncryption(1, &serviceCodeList, req->numBlock, blockList, res->blockData);
#endif
#if PN532_DISABLE_FELICA_CHECK == 1
      pn532_state.parameter = req->numBlock;
      if (pn532_state.parameter == 1) {
        for (uint8_t j = 0; j < 8; j++) {
          res->blockData[0][j] = pn532_state.felica_idm[j];
        }
      } else {
        for (uint8_t j = 0; j < 8; j++) {
          res->blockData[0][j] = pn532_state.felica_idm[j];
        }
        for (uint8_t i = 1; i < 4; i++) {
          for (uint8_t j = 0; j < 16; j++) {
            res->blockData[i][j] = 0;
          }
        }
        res->blockData[1][1] = 1;
      }
      res->RW_status[0] = 0;
      res->RW_status[1] = 0;
      res->numBlock     = req->numBlock;
      res_init(0x0D + req->numBlock * 16);
      res->encap_len = 0x0D + req->numBlock * 16;
      CDC_CARD_IO_SendDataReady();
#endif
      return;
    } break;
    case FelicaWriteWithoutEncryptData: {
#if PN532_DISABLE_FELICA_CHECK == 0
      uint16_t serviceCodeList = req->serviceCodeList[1] << 8 | req->serviceCodeList[0];
      uint16_t blockList       = (uint16_t)(req->blockList_write[0][0] << 8 | req->blockList_write[0][1]);
      PN532_felica_WriteWithoutEncryption(1, &serviceCodeList, 1, &blockList, &req->blockData);
#endif
#if PN532_DISABLE_FELICA_CHECK == 1
      pn532_state.parameter = req->numBlock;
      res_init(0x0C);
      res->RW_status[0] = 0;
      res->RW_status[1] = 0;
      res->encap_len    = res->payload_len;
      CDC_CARD_IO_SendDataReady();
#endif
      return;
    } break;
    default:
      res_init(0);
      res->status = STATUS_INVALID_COMMAND;
  }
  res->encap_len = res->payload_len;
  CDC_CARD_IO_SendDataReady();
}

/**************************************************************************/
/*!
    @brief  Setups the HW
*/
/**************************************************************************/
void PN532_Init()
{
  pn532_state.prefer_mifare = 0;
  pn532_state.poll_fallback = 0;
  PN532_ClearTarget();
  pn532_state.initializing = 1;
  pn532_state.failure_timer_id = 0xFF;
  pn532_state.init_got_response = 0;
  INTR(begin)();
  INTR(wakeup)();
  setTimeout(PN532_getFirmwareVersion, 200);
  setTimeout(PN532_setPassiveActivationRetries, 300);
  setTimeout(PN532_SAMConfig, 400);
  setTimeout(PN532_CheckInitPassthrough, 3000);
#if PN532_DIAG_LED
  setTimeout(PN532_DiagLED, 6500);
#endif
}

/**************************************************************************/
/*!
    @brief  Checks the firmware version of the PN5xx chip

    @returns  The chip's firmware version and ID
*/
/**************************************************************************/
void PN532_getFirmwareVersion(void)
{
  uint8_t packet_buffer[64];
  packet_buffer[0] = (PN532_COMMAND_GETFIRMWAREVERSION);

  if (!PN532_BeginCommand(PN532_GET_VERSION, PN532_TIMEOUT_VAL)) return;

  INTR(writeCommand)(packet_buffer, 1, 0, 0);
}

/**************************************************************************/
/*!
    @brief  Configures the SAM (Secure Access Module)
*/
/**************************************************************************/
void PN532_SAMConfig()
{
  uint8_t packet_buffer[64];
  packet_buffer[0] = PN532_COMMAND_SAMCONFIGURATION;
  packet_buffer[1] = (0x01); // normal mode;
  packet_buffer[2] = (0x00); // timeout 50ms * 20 = 1 second
  packet_buffer[3] = (0x00); //  use IRQ pin

  if (!PN532_BeginCommand(PN532_SAMCONFIG, 5000)) return;

  INTR(writeCommand)(packet_buffer, 4, 0, 0);
}

/**************************************************************************/
/*!
    Sets the MxRtyPassiveActivation uint8_t of the RFConfiguration register

    @param  maxRetries    0xFF to wait forever, 0x00..0xFE to timeout
                          after mxRetries

    @returns 1 if everything executed properly, 0 for an error
*/
/**************************************************************************/
void PN532_setPassiveActivationRetries()
{
  uint8_t packet_buffer[64];
  packet_buffer[0] = (PN532_COMMAND_RFCONFIGURATION);
  packet_buffer[1] = (5);    // Config item 5 (MaxRetries)
  packet_buffer[2] = (0xFF); // MxRtyATR (default = 0xFF)
  packet_buffer[3] = (0x01); // MxRtyPSL (default = 0x01)
  packet_buffer[4] = 0x00;   // One activation attempt per technology per 0x42 (UM0701-02 §7.3.1).

  if (!PN532_BeginCommand(PN532_SET_PASSIVE_ACTIVATION_RETRIES, PN532_TIMEOUT_VAL)) return;

  INTR(writeCommand)(packet_buffer, 5, 0, 0);
}

/**************************************************************************/
/*!
    Sets the RFon/off uint8_t of the RFConfiguration register

    @param  autoRFCA    0x00 No check of the external field before
                        activation

                        0x02 Check the external field before
                        activation

    @param  rFOnOff     0x00 Switch the RF field off, 0x01 switch the RF
                        field on

    @returns    1 if everything executed properly, 0 for an error
*/
/**************************************************************************/

void PN532_setRFField(uint8_t autoRFCA, uint8_t rFOnOff)
{
  PN532_ClearTarget();
  uint8_t packet_buffer[64];
  packet_buffer[0] = (PN532_COMMAND_RFCONFIGURATION);
  packet_buffer[1] = (1);
  packet_buffer[2] = (0x00 | autoRFCA | rFOnOff);

  if (!PN532_BeginCommand(PN532_SET_RFFIELD, PN532_TIMEOUT_VAL)) return;

  INTR(writeCommand)(packet_buffer, 3, 0, 0);
}

/***** ISO14443A Commands ******/

/**************************************************************************/
/*!
    Waits for an ISO14443A target to enter the field

    @param  cardBaudRate  Baud rate of the card
    @param  uid           Pointer to the array that will be populated
                          with the card's UID (up to 7 bytes)
    @param  uidLength     Pointer to the variable that will hold the
                          length of the card's UID.
    @param  timeout       The number of tries before timing out
    @param  inlist        If set to true, the card will be inlisted

    @returns 1 if everything executed properly, 0 for an error
*/
/**************************************************************************/
void PN532_readPassiveTargetID(uint8_t cardbaudrate, uint16_t timeout)
{
  uint8_t packet_buffer[64];
  packet_buffer[0] = (PN532_COMMAND_INLISTPASSIVETARGET);
  packet_buffer[1] = (1); // max 1 cards at once (we can set this to 2 later)
  packet_buffer[2] = (cardbaudrate);

  if (!PN532_BeginCommand(PN532_READ_PASSIVE_TARGET_ID, timeout)) return;

  INTR(writeCommand)(packet_buffer, 3, 0, 0);
}

/***** Mifare Classic Functions ******/

/**************************************************************************/
/*!
    Tries to authenticate a block of memory on a MIFARE card using the
    INDATAEXCHANGE command.  See section 7.3.8 of the PN532 User Manual
    for more information on sending MIFARE and other commands.

    @param  uid           Pointer to a byte array containing the card UID
    @param  uidLen        The length (in bytes) of the card's UID (Should
                          be 4 for MIFARE Classic)
    @param  blockNumber   The block number to authenticate.  (0..63 for
                          1KB cards, and 0..255 for 4KB cards).
    @param  keyNumber     Which key type to use during authentication
                          (0 = MIFARE_CMD_AUTH_A, 1 = MIFARE_CMD_AUTH_B)
    @param  keyData       Pointer to a byte array containing the 6 bytes
                          key value

    @returns 1 if everything executed properly, 0 for an error
*/
/**************************************************************************/
void PN532_mifareclassic_AuthenticateBlock(uint8_t *uid, uint8_t uidLen, uint32_t blockNumber, uint8_t keyNumber, uint8_t *keyData)
{
  // Prepare the authentication command //
  uint8_t packet_buffer[64];
  packet_buffer[0] = (PN532_COMMAND_INDATAEXCHANGE); /* Data Exchange Header */
  packet_buffer[1] = 1;                              /* Max card numbers */
  packet_buffer[2] = (keyNumber ? MIFARE_CMD_AUTH_B : MIFARE_CMD_AUTH_A);
  packet_buffer[3] = blockNumber; /* Block Number (1K = 0..63, 4K = 0..255 */
  // memcpy(packet_buffer + 4, keyData, 6);
  memcpy(packet_buffer + 4, keyData, 6);
  memcpy(packet_buffer + 10, uid, uidLen);

  if (!PN532_BeginCommand(PN532_MIFARE_AUTHENTICATE_BLOCK, PN532_TIMEOUT_VAL)) return;

  INTR(writeCommand)(packet_buffer, 10 + uidLen, 0, 0);
}

/**************************************************************************/
/*!
    Tries to read an entire 16-bytes data block at the specified block
    address.

    @param  blockNumber   The block number to authenticate.  (0..63 for
                          1KB cards, and 0..255 for 4KB cards).
    @param  data          Pointer to the byte array that will hold the
                          retrieved data (if any)

    @returns 1 if everything executed properly, 0 for an error
*/
/**************************************************************************/
void PN532_mifareclassic_ReadDataBlock(uint8_t blockNumber, uint8_t *data)
{
  uint8_t packet_buffer[64];
  /* Prepare the command */
  packet_buffer[0] = (PN532_COMMAND_INDATAEXCHANGE);
  packet_buffer[1] = (1);               /* Card number */
  packet_buffer[2] = (MIFARE_CMD_READ); /* Mifare Read command = 0x30 */
  packet_buffer[3] = (blockNumber);     /* Block Number (0..63 for 1K, 0..255 for 4K) */

  if (!PN532_BeginCommand(PN532_MIFARE_READ_BLOCK, PN532_TIMEOUT_VAL)) return;

  INTR(writeCommand)(packet_buffer, 4, 0, 0);
}

/***** FeliCa Functions ******/
/**************************************************************************/
/*!
    @brief  Poll FeliCa card. PN532 acting as reader/initiator,
            peer acting as card/responder.
    @param[in]  systemCode             Designation of System Code. When sending FFFFh as System Code,
                                       all FeliCa cards can return response.
    @param[in]  _requestCode            Designation of _request Data as follows:
                                         00h: No _request
                                         01h: System Code _request (to acquire System Code of the card)
                                         02h: Communication perfomance _request
    @param[out] idm                    IDm of the card (8 bytes)
    @param[out] pmm                    PMm of the card (8 bytes)
    @param[out] systemCodeResponse     System Code of the card (Optional, 2bytes)
    @return                            = 1: A FeliCa card has detected
                                       = 0: No card has detected
                                       < 0: error
*/
/**************************************************************************/
void PN532_felica_Polling(uint16_t systemCode, uint8_t _requestCode, uint16_t timeout)
{
  uint8_t packet_buffer[64];
  packet_buffer[0] = (PN532_COMMAND_INLISTPASSIVETARGET);
  packet_buffer[1] = (1);
  packet_buffer[2] = (1);
  packet_buffer[3] = (FELICA_CMD_POLLING);
  packet_buffer[4] = ((systemCode >> 8) & 0xFF);
  packet_buffer[5] = (systemCode & 0xFF);
  packet_buffer[6] = (_requestCode);
  packet_buffer[7] = (0);

  if (!PN532_BeginCommand(PN532_FELICA_POLLING, timeout)) return;

  INTR(writeCommand)(packet_buffer, 8, 0, 0);
}

/**************************************************************************/
/*!
    @brief  Sends FeliCa command to the currently inlisted peer

    @param[in]  command         FeliCa command packet. (e.g. 00 FF FF 00 00  for Polling command)
    @param[in]  commandlength   Length of the FeliCa command packet. (e.g. 0x05 for above Polling command )
    @param[out] response        FeliCa response packet. (e.g. 01 NFCID2(8 bytes) PAD(8 bytes)  for Polling response)
    @param[out] responselength  Length of the FeliCa response packet. (e.g. 0x11 for above Polling command )
    @return                          = 1: Success
                                     < 0: error
*/
/**************************************************************************/
static void PN532_felica_SendCommand(const uint8_t *command, uint8_t commandlength)
{
  uint8_t packet_buffer[64];
  packet_buffer[0] = 0x40; // PN532_COMMAND_INDATAEXCHANGE;--
  packet_buffer[1] = pn532_state.inlisted_tag;
  packet_buffer[2] = commandlength + 1;
  INTR(writeCommand)(packet_buffer, 3, command, commandlength);
}

/**************************************************************************/
/*!
    @brief  Sends FeliCa Read Without Encryption command

    @param[in]  numService         Length of the serviceCodeList
    @param[in]  serviceCodeList    Service Code List (Big Endian)
    @param[in]  numBlock           Length of the blockList
    @param[in]  blockList          Block List (Big Endian, This API only accepts 2-byte block list element)
    @param[out] blockData          Block Data
    @return                        = 1: Success
                                   < 0: error
*/
/**************************************************************************/
void PN532_felica_ReadWithoutEncryption(uint8_t numService, const uint16_t *serviceCodeList, uint8_t numBlock, const uint16_t *blockList, uint8_t blockData[][16])
{
  if (numService > FELICA_READ_MAX_SERVICE_NUM) {
    PN532_ImmediateFailure(PN532_FELICA_READ);
    return;
  }
  if (numBlock > 4) {
    PN532_ImmediateFailure(PN532_FELICA_READ);
    return;
  }
  pn532_state.parameter = numBlock;
  uint8_t i, j = 0;
  uint8_t cmdLen = 1 + 8 + 1 + 2 * numService + 1 + 2 * numBlock;
  uint8_t cmd[cmdLen];
  cmd[j++] = FELICA_CMD_READ_WITHOUT_ENCRYPTION;
  for (i = 0; i < 8; ++i) {
    cmd[j++] = pn532_state.felica_idm[i];
  }
  cmd[j++] = numService;
  for (i = 0; i < numService; ++i) {
    cmd[j++] = serviceCodeList[i] & 0xFF;
    cmd[j++] = (serviceCodeList[i] >> 8) & 0xff;
  }
  cmd[j++] = numBlock;
  for (i = 0; i < numBlock; ++i) {
    cmd[j++] = (blockList[i] >> 8) & 0xFF;
    cmd[j++] = blockList[i] & 0xff;
  }

  if (!PN532_BeginCommand(PN532_FELICA_READ, PN532_TIMEOUT_VAL)) return;
  PN532_felica_SendCommand(cmd, cmdLen);
}

/**************************************************************************/
/*!
    @brief  Sends FeliCa Write Without Encryption command

    @param[in]  numService         Length of the serviceCodeList
    @param[in]  serviceCodeList    Service Code List (Big Endian)
    @param[in]  numBlock           Length of the blockList
    @param[in]  blockList          Block List (Big Endian, This API only accepts 2-byte block list element)
    @param[in]  blockData          Block Data (each Block has 16 bytes)
    @return                        = 1: Success
                                   < 0: error
*/
/**************************************************************************/
void PN532_felica_WriteWithoutEncryption(uint8_t numService, const uint16_t *serviceCodeList, uint8_t numBlock, const uint16_t *blockList, uint8_t blockData[][16])
{
  if (numService > FELICA_WRITE_MAX_SERVICE_NUM) {
    PN532_ImmediateFailure(PN532_FELICA_WRITE);
    return;
  }
  if (numBlock > FELICA_WRITE_MAX_BLOCK_NUM) {
    PN532_ImmediateFailure(PN532_FELICA_WRITE);
    return;
  }
  pn532_state.parameter = numBlock;
  uint8_t i, j = 0, k;
  uint8_t cmdLen = 1 + 8 + 1 + 2 * numService + 1 + 2 * numBlock + 16 * numBlock;
  uint8_t cmd[cmdLen];
  cmd[j++] = FELICA_CMD_WRITE_WITHOUT_ENCRYPTION;
  for (i = 0; i < 8; ++i) {
    cmd[j++] = pn532_state.felica_idm[i];
  }
  cmd[j++] = numService;
  for (i = 0; i < numService; ++i) {
    cmd[j++] = serviceCodeList[i] & 0xFF;
    cmd[j++] = (serviceCodeList[i] >> 8) & 0xff;
  }
  cmd[j++] = numBlock;
  for (i = 0; i < numBlock; ++i) {
    cmd[j++] = (blockList[i] >> 8) & 0xFF;
    cmd[j++] = blockList[i] & 0xff;
  }
  for (i = 0; i < numBlock; ++i) {
    for (k = 0; k < 16; k++) {
      cmd[j++] = blockData[i][k];
    }
  }

  if (!PN532_BeginCommand(PN532_FELICA_WRITE, PN532_TIMEOUT_VAL)) return;
  PN532_felica_SendCommand(cmd, cmdLen);
}
