#ifndef __PN532_UART_H
#define __PN532_UART_H

#include "bsp.h"
#include "pn532.h"

#define PN532_UART_TIMEOUT PN532_TIMEOUT_VAL

/**
 * @brief 是否启用串口直通模式
 * 0 - 禁用
 * 1 - 模式1
 * 2 - 模式2
 */
extern volatile uint8_t PN532_UART_DIRECT;

/**
 * @brief 是否启用串口转发
 * 0 - 禁用
 * 1 - 转发到 LED IO
 */
#define PN532_UART_FORWARD 0

void PN532_UART_Check(uint8_t *buffer, uint8_t *size);
void PN532_UART_EnablePassthrough(void);

typedef struct
{
  void (*begin)(void);
  void (*wakeup)(void);
  void (*writeCommand)(const uint8_t *header, uint8_t hlen, const uint8_t *body, uint8_t blen);
  void (*getResponse)(uint8_t *buf, uint8_t *len);
} __packed PN532_Interface;

extern PN532_Interface PN532_UART;

#define PN532_INTERFACE_UART

#endif // !__PN532_UART_H