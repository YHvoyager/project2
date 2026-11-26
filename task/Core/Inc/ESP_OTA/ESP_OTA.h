#ifndef __ESP_OTA_H
#define __ESP_OTA_H

/* 头文件只引它自己接口需要的类型。
 * W25Q16 / CRC32 / fw_header 是实现细节，放在 .c 里引 ——
 * 否则任何 include 本文件的地方都会被连带拖进这些依赖。 */
#include <stdint.h>


#define OTA_SYNC1 0xAA
#define OTA_SYNC2 0x55
#define OTA_CMD_START 0x01
#define OTA_CMD_DATA 0x02
#define OTA_CMD_END   0x03
#define OTA_CMD_HEARTBEAT 0x7Fu
#define OTA_HEARTBEAT_ACK 0x7Eu
#define OTA_ACK 0x06
#define OTA_NAK 0x015
#define OTA_SEQ_CTRL 0xFFFFu
#define OTA_BLOCK_MAX 1024u
#define OTA_ERR_CRC16 0x01
#define OTA_ERR_LEN   0x02                            //长度非法
#define OTA_ERR_FLASH   0x03                            //写flash失败
#define OTA_ERR_CRC32   0x04                            //CRC32不符
#define OTA_ERR_STATE   0x05                            //状态错



void    ESP_OTA_Init(void);
void    ESP_OTA_Feed(const uint8_t *data, uint16_t len);
uint8_t  ESP_OTA_Active(void);
void     ESP_OTA_Abort(void);
uint8_t  ESP_OTA_HeartbeatExpired(uint32_t now, uint32_t timeout_ms);

#endif