/* WifiStore.c —— 把"最近连上的热点"记到 SD 卡，下次开机自连
 *
 * 文件格式和理由见 WifiStore.h。
 * 这里只管文件读写，不碰 AT 指令；连接逻辑在 ESP_LINK.c。
 */
#include "Communication/WifiStore.h"
#include "Utils/SD.h"
#include "fatfs.h"
#include <stdio.h>
#include <string.h>

#define WIFI_FILE "0:/wifi.txt"

/* 33 + 65 + "\r\n\r\n" 的余量 */
#define WIFI_BUF_SZ (ESP_SSID_MAX + ESP_PWD_MAX + 8)

uint8_t WifiStore_Load(char *ssid, uint16_t ssid_max, char *pwd, uint16_t pwd_max)
{
    FIL f;
    FRESULT r;
    UINT br = 0;
    char buf[WIFI_BUF_SZ];
    char *p1;
    char *p2 = NULL;
    char *nl;
    uint8_t ok = 0u;

    if ((ssid == NULL) || (pwd == NULL) || (ssid_max == 0u) || (pwd_max == 0u))
    {
        return 0u;
    }

    ssid[0] = '\0';
    pwd[0] = '\0';

    if (!SD_Take(2000u))
    {
        return 0u;
    }

    r = f_open(&f, WIFI_FILE, FA_READ);
    if (r == FR_OK)
    {
        if ((f_read(&f, buf, sizeof(buf) - 1u, &br) == FR_OK) && (br > 0u))
        {
            buf[br] = '\0';

            /* Windows 记事本写出来是 CRLF，所以 \r 也要当行尾剥掉。
             * 剥完 \r 之后 p2 可能指向空串，那表示"开放网络，密码为空"。 */
            p1 = buf;
            nl = strpbrk(p1, "\r\n");
            if (nl != NULL)
            {
                *nl = '\0';
                p2 = nl + 1;
            }

            if (p2 != NULL)
            {
                while ((*p2 == '\r') || (*p2 == '\n'))
                {
                    p2++;
                }
                nl = strpbrk(p2, "\r\n");
                if (nl != NULL)
                {
                    *nl = '\0';
                }
            }

            if (p1[0] != '\0')
            {
                strncpy(ssid, p1, (size_t)(ssid_max - 1u));
                ssid[ssid_max - 1u] = '\0';

                if (p2 != NULL)
                {
                    strncpy(pwd, p2, (size_t)(pwd_max - 1u));
                    pwd[pwd_max - 1u] = '\0';
                }

                ok = 1u;
            }
        }
        (void)f_close(&f);
    }
    else if (r != FR_NO_FILE)
    {
        /* FR_NO_FILE 是正常的（第一次开机还没记忆），不用报错 */
        printf("[WIFI] store read fail: %d\r\n", (int)r);
    }

    SD_Give();
    return ok;
}

uint8_t WifiStore_Save(const char *ssid, const char *pwd)
{
    FIL f;
    FRESULT r;
    UINT bw = 0;
    char buf[WIFI_BUF_SZ];
    int n;
    uint8_t ok = 0u;

    if ((ssid == NULL) || (ssid[0] == '\0'))
    {
        return 0u;
    }
    if (pwd == NULL)
    {
        pwd = "";
    }

    if (!SD_Take(2000u))
    {
        return 0u;
    }

    if (f_open(&f, WIFI_FILE, FA_CREATE_ALWAYS | FA_WRITE) == FR_OK)
    {
        n = snprintf(buf, sizeof(buf), "%s\r\n%s\r\n", ssid, pwd);

        if ((n > 0) && (n < (int)sizeof(buf)) &&
            (f_write(&f, buf, (UINT)n, &bw) == FR_OK) && (bw == (UINT)n))
        {
            ok = 1u;
        }

        /* close 才把 FAT 表和目录项刷盘，掉电最多丢这一次 */
        if (f_close(&f) != FR_OK)
        {
            ok = 0u;
        }
    }
    else
    {
        printf("[WIFI] store write fail\r\n");
    }

    SD_Give();
    return ok;
}
