#include "Communication/W25Q16.h"
#include "spi.h"
#include "gpio.h"

extern SPI_HandleTypeDef hspi1;

#define W25_CMD_WRITE_ENABLE 0x06u
#define W25_CMD_READ_STATUS 0x05u
#define W25_CMD_READ_ID 0x9Fu
#define W25_CMD_READ_DATA 0x03u
#define W25_CMD_PAGE_PROGRAM 0x02u
#define W25_CMD_SECTOR_ERASE 0x20u

#define W25_STATUS_BUSY 0x01u

//
// @brief 锁定 W25Q16 总线
//
static HAL_StatusTypeDef W25_BusLock(void)
{
    if (SPI1_MutexTake(pdMS_TO_TICKS(1000u)) != pdTRUE)
    {
        return HAL_TIMEOUT;
    }

    return HAL_OK;
}

//
// @brief 解锁 W25Q16 总线
//
static void W25_BusUnlock(void)
{
    (void)SPI1_MutexGive();
}

//
// @brief 使能 W25Q16 选中
//
static void W25_CS_Enable(void)
{
    HAL_GPIO_WritePin(W25_CS_GPIO_Port, W25_CS_Pin, GPIO_PIN_RESET);
}

//
// @brief 禁用 W25Q16 选中
//
static void W25_CS_Disable(void)
{
    HAL_GPIO_WritePin(W25_CS_GPIO_Port, W25_CS_Pin, GPIO_PIN_SET);
}

//
// @brief 分时复用SPI1 MISO引脚
//
static HAL_StatusTypeDef W25_SPI_Select(void)
{
    GPIO_InitTypeDef GPIO_InitStruct = {0}; // GPIO 初始化结构体

    HAL_StatusTypeDef result = W25_BusLock();

    if (result != HAL_OK)
    {
        return result;
    }

    __HAL_SPI_DISABLE(&hspi1);

    /* PA6 退出 SPI1_MISO 复用，改为普通输入 */
    GPIO_InitStruct.Pin = TFT_MISO_Pin;
    GPIO_InitStruct.Mode = GPIO_MODE_INPUT;
    GPIO_InitStruct.Pull = GPIO_NOPULL;
    HAL_GPIO_Init(TFT_MISO_GPIO_Port, &GPIO_InitStruct);

    /* PB4 切换为 SPI1_MISO */
    GPIO_InitStruct.Pin = W25_MISO_Pin;
    GPIO_InitStruct.Mode = GPIO_MODE_AF_PP;
    GPIO_InitStruct.Pull = GPIO_NOPULL;
    GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    GPIO_InitStruct.Alternate = GPIO_AF5_SPI1;
    HAL_GPIO_Init(W25_MISO_GPIO_Port, &GPIO_InitStruct);

    __HAL_SPI_ENABLE(&hspi1);
    return HAL_OK;
}

//
// @brief 取消分时复用SPI1 MISO引脚
//
static void W25_SPI_Deselect(void)
{
    /*
     * 关闭 SPI1
     */
    GPIO_InitTypeDef GPIO_InitStruct = {0}; // GPIO 初始化结构体

    __HAL_SPI_DISABLE(&hspi1);

    /*
     * PB4 恢复为普通输入
     */
    GPIO_InitStruct.Pin = W25_MISO_Pin;
    GPIO_InitStruct.Mode = GPIO_MODE_INPUT;
    GPIO_InitStruct.Pull = GPIO_NOPULL;
    HAL_GPIO_Init(W25_MISO_GPIO_Port, &GPIO_InitStruct);

    /*
     * PA6 恢复为 SPI1_MISO
     */
    GPIO_InitStruct.Pin = TFT_MISO_Pin;
    GPIO_InitStruct.Mode = GPIO_MODE_AF_PP;
    GPIO_InitStruct.Pull = GPIO_NOPULL;
    GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    GPIO_InitStruct.Alternate = GPIO_AF5_SPI1;
    HAL_GPIO_Init(TFT_MISO_GPIO_Port, &GPIO_InitStruct);

    /*
     * 重新打开 SPI1
     */
    __HAL_SPI_ENABLE(&hspi1);
    W25_BusUnlock();
}

static HAL_StatusTypeDef W25_SPI_WriteByte(uint8_t data)
{
    return HAL_SPI_Transmit(&hspi1,
                            &data,
                            1u,
                            100u);
}

static HAL_StatusTypeDef W25_SPI_ReadByte(uint8_t *data)
{
    uint8_t dummy = 0xFFu;

    if (data == NULL)
    {
        return HAL_ERROR;
    }

    return HAL_SPI_TransmitReceive(&hspi1,
                                   &dummy,
                                   data,
                                   1u,
                                   100u);
}

//
// @brief 读取 W25Q16 状态寄存器 SR1
// @param status 状态寄存器值的指针
// @return HAL_StatusTypeDef
//
static HAL_StatusTypeDef W25_ReadStatus(uint8_t *status)
{
    HAL_StatusTypeDef result;

    if (status == NULL)
    {
        return HAL_ERROR;
    }

    /* 切换 SPI1 MISO 到 PB4 */
    result = W25_SPI_Select();
    if (result != HAL_OK)
    {
        return result;
    }

    /* 选中 W25Q16 */
    W25_CS_Enable();

    /* 发送读取状态寄存器命令 */
    result = W25_SPI_WriteByte(W25_CMD_READ_STATUS);

    if (result == HAL_OK)
    {
        /* 读取 SR1，并写入调用者提供的变量 */
        result = W25_SPI_ReadByte(status);
    }

    /* 无论通信成功还是失败，都恢复硬件状态 */
    W25_CS_Disable();
    W25_SPI_Deselect();

    return result;
}

//
// @brief 使能 W25Q16 写入使能位
//
static HAL_StatusTypeDef W25_WriteEnable(void)
{
    HAL_StatusTypeDef result;

    /* 将 SPI1 的 MISO 切换到 PB4 */
    result = W25_SPI_Select();
    if (result != HAL_OK)
    {
        return result;
    }

    /* 选中 W25Q16 */
    W25_CS_Enable();

    /* 发送 Write Enable 命令 */
    result = W25_SPI_WriteByte(W25_CMD_WRITE_ENABLE);

    /* 释放 W25Q16 */
    W25_CS_Disable();

    /* 将 SPI1 的 MISO 切回屏幕使用的 PA6 */
    W25_SPI_Deselect();

    return result;
}

//
// @brief 发送 W25Q16 地址字节
//
static HAL_StatusTypeDef W25_SPI_WriteAddress(uint32_t address)
{
    HAL_StatusTypeDef result;

    /*
     * 发送 address 的高 8 位
     */
    result = W25_SPI_WriteByte(address >> 16);
    if (result != HAL_OK)
    {
        return result;
    }

    /*
     * 发送 address 的中间 8 位
     */
    result = W25_SPI_WriteByte((uint8_t)(address >> 8));
    if (result != HAL_OK)
    {
        return result;
    }

    /*
     * 发送 address 的低 8 位
     */
    result = W25_SPI_WriteByte((uint8_t)address);
    if (result != HAL_OK)
    {
        return result;
    }

    return result;
}

//
// @brief 读取 W25Q16 ID
//
HAL_StatusTypeDef W25_ReadID(uint32_t *id)
{
    HAL_StatusTypeDef result;
    uint8_t manufacturer_id;
    uint8_t memory_type;
    uint8_t capacity;

    if (id == NULL)
    {
        return HAL_ERROR;
    }

    result = W25_SPI_Select();
    if (result != HAL_OK)
    {
        return result;
    }
    W25_CS_Enable();

    result = W25_SPI_WriteByte(W25_CMD_READ_ID);

    if (result == HAL_OK)
    {
        result = W25_SPI_ReadByte(&manufacturer_id);
    }

    if (result == HAL_OK)
    {
        result = W25_SPI_ReadByte(&memory_type);
    }

    if (result == HAL_OK)
    {
        result = W25_SPI_ReadByte(&capacity);
    }

    W25_CS_Disable();
    W25_SPI_Deselect();

    if (result == HAL_OK)
    {
        *id = ((uint32_t)manufacturer_id << 16) | ((uint32_t)memory_type << 8) | (uint32_t)capacity;
    }

    return result;
}

//
// @brief 等待 W25Q16 状态寄存器 BUSY 位清零
//
HAL_StatusTypeDef W25_WaitBusy(uint32_t timeout)
{
    uint32_t start_tick;
    uint8_t status;
    HAL_StatusTypeDef result;

    start_tick = HAL_GetTick();

    while (1)
    {
        result = W25_ReadStatus(&status);

        if (result != HAL_OK)
        {
            return result;
        }

        if ((status & W25_STATUS_BUSY) == 0u)
        {
            return HAL_OK;
        }

        if ((HAL_GetTick() - start_tick) >= timeout)
        {
            return HAL_TIMEOUT;
        }
    }
}

//
// @brief 从 W25Q16 读取数据
// @param address 起始地址
// @param buffer 接收缓冲区
// @param length 读取字节数
// @return HAL_StatusTypeDef
//
HAL_StatusTypeDef W25_Read(uint32_t address,
                           uint8_t *buffer,
                           uint32_t length)
{
    HAL_StatusTypeDef result; // SPI 事务结果
    uint32_t offset = 0u;     // 已读取的字节数
    uint32_t remaining;       // 剩余字节数
    uint16_t chunk_length;    // 一次读取的字节数

    /* 检查接收缓冲区 */
    if (buffer == NULL)
    {
        return HAL_ERROR;
    }

    /* 没有数据需要读取 */
    if (length == 0u)
    {
        return HAL_OK;
    }

    /* 检查起始地址 */
    if (address >= W25Q16_CHIP_SIZE)
    {
        return HAL_ERROR;
    }

    /* 检查读取范围是否超过芯片容量 */
    if (length > (W25Q16_CHIP_SIZE - address))
    {
        return HAL_ERROR;
    }

    /*
     * 切换 SPI1 MISO 到 PB4
     */
    result = W25_SPI_Select();
    if (result != HAL_OK)
    {
        return result;
    }

    /*
     * 选中 W25Q16
     */
    W25_CS_Enable();

    /*
     * 发送普通读取命令 0x03
     */
    result = W25_SPI_WriteByte(W25_CMD_READ_DATA);

    /*
     * 发送 24 位地址
     */
    if (result == HAL_OK)
    {
        result = W25_SPI_WriteAddress(address);
    }

    /*
     * 连续读取数据
     *
     * HAL_SPI_Receive() 的 Size 参数是 uint16_t，
     * 因此一次最多读取 65535 字节。
     */
    remaining = length;

    while ((result == HAL_OK) && (remaining > 0u))
    {
        if (remaining > 65535u)
        {
            chunk_length = 65535u;
        }
        else
        {
            chunk_length = (uint16_t)remaining;
        }

        result = HAL_SPI_Receive(&hspi1,
                                 &buffer[offset],
                                 chunk_length,
                                 1000u);

        offset += chunk_length;
        remaining -= chunk_length;
    }

    /*
     * 释放 W25Q16
     */
    W25_CS_Disable();

    /*
     * SPI1 的 MISO 切回 PA6
     */
    W25_SPI_Deselect();

    return result;
}

//
// @brief 扇区擦除
// @param address 扇区起始地址
// @return HAL_StatusTypeDef
//
HAL_StatusTypeDef W25_SectorErase(uint32_t address)
{
    HAL_StatusTypeDef result;

    /*
     * 地址必须位于芯片范围内
     */
    if (address >= W25Q16_CHIP_SIZE)
    {
        return HAL_ERROR;
    }

    /*
     * 扇区擦除地址必须按 4 KB 对齐
     */
    if ((address % W25Q16_SECTOR_SIZE) != 0u)
    {
        return HAL_ERROR;
    }

    /*
     * 擦除前必须执行写使能
     */
    result = W25_WriteEnable();

    if (result != HAL_OK)
    {
        return result;
    }

    /*
     * 切换 SPI1 的 MISO 到 PB4
     */
    result = W25_SPI_Select();
    if (result != HAL_OK)
    {
        return result;
    }

    /*
     * 选中 W25Q16
     */
    W25_CS_Enable();

    /*
     * 发送扇区擦除命令
     */
    result = W25_SPI_WriteByte(W25_CMD_SECTOR_ERASE);

    /*
     * 发送 24 位地址
     */
    if (result == HAL_OK)
    {
        result = W25_SPI_WriteAddress(address);
    }

    /*
     * 释放 W25Q16，并恢复屏幕使用的 MISO
     */
    W25_CS_Disable();
    W25_SPI_Deselect();

    /*
     * 命令发送失败时，不进入等待
     */
    if (result != HAL_OK)
    {
        return result;
    }

    /*
     * 扇区擦除是芯片内部异步操作。
     * 必须轮询 BUSY，不能只依靠固定延时。
     */
    return W25_WaitBusy(1000u);
}

//
// @brief 页编程
// @param address 起始地址
// @param buffer 数据缓冲区
// @param length 数据字节数
// @return HAL_StatusTypeDef
//
HAL_StatusTypeDef W25_PageWrite(uint32_t address,
                                const uint8_t *buffer,
                                uint32_t length)
{
    HAL_StatusTypeDef result;

    /*
     * 检查数据缓冲区
     */
    if (buffer == NULL)
    {
        return HAL_ERROR;
    }

    /*
     * 空长度不需要执行任何操作
     */
    if (length == 0u)
    {
        return HAL_OK;
    }

    /*
     * 一次页编程最多 256 字节
     */
    if (length > W25Q16_PAGE_SIZE)
    {
        return HAL_ERROR;
    }

    /*
     * 检查起始地址
     */
    if (address >= W25Q16_CHIP_SIZE)
    {
        return HAL_ERROR;
    }

    /*
     * 检查写入范围是否超出芯片容量
     */
    if (length > (W25Q16_CHIP_SIZE - address))
    {
        return HAL_ERROR;
    }

    /*
     * 检查是否跨越页边界
     */
    if (((address % W25Q16_PAGE_SIZE) + length)
        > W25Q16_PAGE_SIZE)
    {
        return HAL_ERROR;
    }

    /*
     * 写入之前必须开启写使能
     */
    result = W25_WriteEnable();

    if (result != HAL_OK)
    {
        return result;
    }

    /*
     * 切换 SPI1 MISO 到 PB4
     */
    result = W25_SPI_Select();
    if (result != HAL_OK)
    {
        return result;
    }

    /*
     * 选中 W25Q16
     */
    W25_CS_Enable();

    /*
     * 发送页编程命令
     */
    result = W25_SPI_WriteByte(W25_CMD_PAGE_PROGRAM);

    /*
     * 发送 24 位地址
     */
    if (result == HAL_OK)
    {
        result = W25_SPI_WriteAddress(address);
    }

    /*
     * 发送页数据
     */
    if (result == HAL_OK)
    {
        result = HAL_SPI_Transmit(&hspi1,
                                  buffer,
                                  (uint16_t)length,
                                  1000u);
    }

    /*
     * 结束 SPI 事务
     */
    W25_CS_Disable();
    W25_SPI_Deselect();

    /*
     * 命令或数据发送失败
     */
    if (result != HAL_OK)
    {
        return result;
    }

    /*
     * 等待 W25Q16 完成内部编程
     */
    return W25_WaitBusy(1000u);
}
//
// @brief 跨页写入 W25Q16 数据
// @param address 起始地址
// @param buffer 数据缓冲区
// @param length 数据字节数
// @return HAL_StatusTypeDef
//
HAL_StatusTypeDef W25_Write(uint32_t address,
                            const uint8_t *buffer,
                            uint32_t length)
{
    HAL_StatusTypeDef result;
    uint32_t offset = 0u;
    uint32_t page_offset;
    uint32_t page_remaining;
    uint32_t write_length;

    if (buffer == NULL)
    {
        return HAL_ERROR;
    }

    if (length == 0u)
    {
        return HAL_OK;
    }

    if (address >= W25Q16_CHIP_SIZE)
    {
        return HAL_ERROR;
    }

    if (length > (W25Q16_CHIP_SIZE - address))
    {
        return HAL_ERROR;
    }

    while (offset < length)
    {
        page_offset = address % W25Q16_PAGE_SIZE;
        page_remaining = W25Q16_PAGE_SIZE - page_offset;
        write_length = length - offset;

        if (write_length > page_remaining)
        {
            write_length = page_remaining;
        }

        result = W25_PageWrite(address,
                               &buffer[offset],
                               write_length);

        if (result != HAL_OK)
        {
            return result;
        }

        address += write_length;
        offset += write_length;
    }

    return HAL_OK;
}
