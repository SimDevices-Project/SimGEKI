/********************************** (C) COPYRIGHT *******************************
 * File Name          : usb_mem.c
 * Author             : WCH
 * Version            : V1.0.0
 * Date               : 2021/08/08
 * Description        : Utility functions for memory transfers to/from PMA
*********************************************************************************
* Copyright (c) 2021 Nanjing Qinheng Microelectronics Co., Ltd.
* Attention: This software (modified or not) and binary are used for 
* microcontroller manufactured by Nanjing Qinheng Microelectronics.
*******************************************************************************/ 
#include "usb_lib.h"


/*******************************************************************************
 * @fn           UserToPMABufferCopy
 *
 * @brief        Copy a buffer from user memory area to packet memory area (PMA)
 *
 * @param        pbUsrBuf: pointer to user memory area.
 *                  wPMABufAddr: address into PMA.
 *                  wNBytes: no. of bytes to be copied.
 *
 * @param        None	.
 */
void UserToPMABufferCopy(uint8_t *pbUsrBuf, uint16_t wPMABufAddr, uint16_t wNBytes)
{
  volatile uint16_t *pdwVal = (volatile uint16_t *)(wPMABufAddr * 2 + PMAAddr);
  for (uint16_t i = wNBytes >> 1; i != 0; i--)
  {
    *pdwVal = pbUsrBuf[0] | ((uint16_t)pbUsrBuf[1] << 8);
    pdwVal += 2;
    pbUsrBuf += 2;
  }
  if (wNBytes & 1) *pdwVal = *pbUsrBuf;
}

/*******************************************************************************
 * @fn          PMAToUserBufferCopy
 *
 * @brief       Copy a buffer from user memory area to packet memory area (PMA)
 *
 * @param       pbUsrBuf: pointer to user memory area.
 *                  wPMABufAddr: address into PMA.
 *                  wNBytes:  no. of bytes to be copied.
 *
 * @param       None. 
 */
void PMAToUserBufferCopy(uint8_t *pbUsrBuf, uint16_t wPMABufAddr, uint16_t wNBytes)
{
  volatile uint32_t *pdwVal = (volatile uint32_t *)(wPMABufAddr * 2 + PMAAddr);
  for (uint16_t i = wNBytes >> 1; i != 0; i--)
  {
    uint16_t value = *pdwVal++;
    *pbUsrBuf++ = (uint8_t)value;
    *pbUsrBuf++ = (uint8_t)(value >> 8);
  }
  if (wNBytes & 1) *pbUsrBuf = (uint8_t)*pdwVal;
}






