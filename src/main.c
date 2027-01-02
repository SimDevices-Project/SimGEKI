/*
 * SimGEKI
 * Copyright (c) 2024 SimDevices, Handle
 */

#include "bsp.h"
#include "timeout.h"

#include "data.h"

#include "led.h"
#include "hidio.h"
#include "cdc.h"
#include "pn532.h"
#include "sleep.h"

#include "usb_lib.h"
#include "usb_istr.h"

#include "debug.h"

// USB 回调在中断中执行，唤醒操作交给主循环。
void RESET_Callback(void)
{
  queueMicrotask(Sleep_Alive);
}

void WKUP_Callback(void)
{
  queueMicrotask(Sleep_Alive);
}

int main(void)
{
  SystemInit();
  SystemCoreClockUpdate();

  RCC_PCLK2Config(RCC_HCLK_Div2); // RCC2 时钟 2 分频

  NVIC_PriorityGroupConfig(NVIC_PriorityGroup_1);

  Delay_Init();

  Delay_Ms(50);

  LoadData();
  CDC_Init();
  Set_USBConfig();
  USB_Interrupts_Config();
  USB_Init();

  Delay_Ms(10);

  Timeout_Init();
  Sleep_Init();

  LED_Init();
  HIDIO_Init();
  PN532_Init();

  LED_Animation_PowerOn();

  setInterval(LED_Refresh, 20);
  setInterval(HIDIO_Update, 1);
  setInterval(CDC_Check, CDC_CHECK_MS);
  setInterval(PN532_Check, 10);

  while (1) {
    Timer_Process();
  }
}
