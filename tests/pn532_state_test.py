"""PN532 transaction regressions; run with python tests/pn532_state_test.py."""
from pathlib import Path
import subprocess
import tempfile
root = Path(__file__).resolve().parents[1]
source = r"""
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#define __BSP_H
#define __packed __attribute__((packed))
#define xdata
#include "pn532.h"
#include "pn532_uart.h"
#include "cdc.h"
#include "data.h"
uint8_t request_buf[64],response_buf[128];
CDC_Struct cdc_card_io={.Req_PacketBuf=request_buf,.Res_PacketBuf=response_buf};
volatile uint8_t PN532_UART_DIRECT;
RamData ram; RamData *GlobalData=&ram;
uint8_t cleared=255;
uint8_t setTimeout(void (*cb)(void),uint32_t t){return 3;}
void clearTimeout(uint8_t id){cleared=id;}
unsigned sent;
void CDC_CARD_IO_SendDataReady(void){sent++;}
void PN532_UART_EnablePassthrough(void){PN532_UART_DIRECT=2;}
void nop(void){}
void send(const uint8_t*h,uint8_t n,const uint8_t*b,uint8_t m){}
uint8_t incoming[128],incoming_len;
void receive(uint8_t*b,uint8_t*n){memcpy(b,incoming,incoming_len);*n=incoming_len;}
PN532_Interface PN532_UART={nop,nop,send,receive};
#include "pn532.c"
static void frame(const uint8_t *data,uint8_t len,uint8_t command) {
 incoming[0]=0;incoming[1]=0;incoming[2]=255;incoming[3]=len+2;incoming[4]=-(len+2);
 incoming[5]=0xD5;incoming[6]=command;memcpy(incoming+7,data,len);
 uint8_t sum=(uint8_t)(0xD5+command);for(int i=0;i<len;i++)sum+=data[i];
 incoming[7+len]=-sum;incoming[8+len]=0;incoming_len=len+9;
 pn532_state.option_status=PN532_WAITING_FOR_RESPONSE;
}
int main(void){
 AIME_Request *req=(void*)request_buf;AIME_Response *res=(void*)response_buf;
 pn532_state.failure_timer_id=3;cleared=255;
 req->numBlock=1;pn532_state.command_status=PN532_FELICA_READ;
 pn532_state.option_status=PN532_WAITING_FOR_RESPONSE;PN532_Failed();
 assert(res->status==STATUS_CARD_ERROR && res->payload_len==0);
 assert(pn532_state.failure_timer_id==255);PN532_BeginCommand(PN532_FELICA_READ,100);assert(cleared==255);
 pn532_state.command_status=PN532_MIFARE_READ_BLOCK;
 uint8_t block[17]={0};memset(block+1,0x42,16);
 for(int n=0;n<17;n++){frame(block,n,0x41);PN532_Check();assert(res->status!=STATUS_OK);}
 frame(block,17,0x41);PN532_Check();assert(res->status==STATUS_OK && res->block[15]==0x42);
 pn532_state.command_status=PN532_FELICA_POLLING;uint8_t poll[22]={1,1,20};
 for(int n=0;n<22;n++){frame(poll,n,0x4B);PN532_Check();assert(res->status!=STATUS_OK);}
 frame(poll,22,0x4B);PN532_Check();assert(res->status==STATUS_OK);
 pn532_state.command_status=PN532_FELICA_READ;
 for(int n=0;n<13;n++){frame(block,n,0x41);PN532_Check();assert(res->status!=STATUS_OK);}
 // Neither the boot probes nor the already-acknowledged RF operation own a CDC reply.
 sent=0;
 for(unsigned cmd=PN532_SAMCONFIG;cmd<=PN532_SET_RFFIELD;cmd++){
  PN532_BeginCommand(cmd,100);
  frame(block,1,0x41);PN532_Check();assert(!sent);
  PN532_Failed();assert(!sent);
 }
 PN532_Init();assert(!PN532_CanAcceptRequest());PN532_SAMConfig();
 frame(block,0,0x15);PN532_Check();assert(PN532_CanAcceptRequest() && !sent);
 PN532_setRFField(0,1);assert(!PN532_CanAcceptRequest());
 frame(block,0,0x33);PN532_Check();assert(!sent && PN532_CanAcceptRequest());
 PN532_Init();PN532_SAMConfig();PN532_CheckInitPassthrough();
 assert(PN532_UART_DIRECT==2 && !sent && PN532_CanAcceptRequest());

 // Reject a block count that cannot fit the fixed MIFARE/FeliCa reply storage.
 PN532_UART_DIRECT=0;
 req->encap_code=6;req->numService=1;req->payload_len=30;req->numBlock=5;
 PN532_felica_through();assert(res->status==STATUS_INVALID_DATA && sent==1);
 req->numBlock=4;req->payload_len=29;
 PN532_felica_through();assert(res->status==STATUS_INVALID_DATA && sent==2);
 req->payload_len=30;PN532_felica_through();
 assert(sent==2 && pn532_state.command_status==PN532_FELICA_READ);
}
"""
with tempfile.TemporaryDirectory(prefix="simgeki-pn532-state-") as directory:
    path=Path(directory)
    (path/"test.c").write_text(source,encoding="utf-8")
    (path/"host.h").write_text("#include <stdint.h>\n#include <stddef.h>\n#define __BSP_H\n#define __packed __attribute__((packed))\n")
    subprocess.run(["gcc","-std=c99","-fshort-enums","-include",str(path/"host.h"),
                    "-I"+str(root/"src/lib"),str(path/"test.c"),str(root/"src/lib/felica-inject.c"),
                    "-o",str(path/"test.exe")],check=True)
    subprocess.run([str(path/"test.exe")],check=True)
print("PASS: PN532 state and response handling")
