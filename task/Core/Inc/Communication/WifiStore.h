#ifndef __WIFI_STORE_H__
#define __WIFI_STORE_H__

#include "main.h"
#include "Communication/ESP12S.h" /* ESP_SSID_MAX / ESP_PWD_MAX */

/* ---------------- WiFi 记忆（存 SD 卡） ----------------
 * 文件：0:/wifi.txt
 * 格式：两行纯文本
 *       第一行  SSID
 *       第二行  密码（开放网络为空行）
 *
 * 为什么不用 "ssid,pwd" 写一行：
 *   SSID 里可以合法地出现逗号（"我的家,5G"），一行式解析会把名字切碎。
 *   两行格式没有这个问题 —— SSID 和密码都不可能含换行符。
 *
 * ★ 读写都会先拿 SD 锁（见 SD.h）。FatFs 是 _FS_REENTRANT=0，
 *   本模块和多任务写卡之间必须串行。
 * ★ 卡没挂载 / 文件不存在时返回 0，调用方应退回 wifi_config.h 的默认值。
 * ========================================================= */

/* 读记忆。成功返回 1，并把 ssid/pwd 填好（pwd 可能是空串 = 开放网络）。
 * 失败返回 0，两个缓冲都会被清成空串。 */
uint8_t WifiStore_Load(char *ssid, uint16_t ssid_max, char *pwd, uint16_t pwd_max);

/* 写记忆。整文件覆盖写。成功返回 1。 */
uint8_t WifiStore_Save(const char *ssid, const char *pwd);

#endif
