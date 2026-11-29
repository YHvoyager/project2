/* USER CODE BEGIN Header */
/**
 ******************************************************************************
 * @file           : main.c
 * @brief          : Main program body
 ******************************************************************************
 * @attention
 *
 * Copyright (c) 2026 STMicroelectronics.
 * All rights reserved.
 *
 * This software is licensed under terms that can be found in the LICENSE file
 * in the root directory of this software component.
 * If no LICENSE file comes with this software, it is provided AS-IS.
 *
 ******************************************************************************
 */
/* USER CODE END Header */
/* Includes ------------------------------------------------------------------*/
#include "main.h"
#include "adc.h"
#include "dma.h"
#include "fatfs.h"
#include "rtc.h"
#include "sdio.h"
#include "spi.h"
#include "usart.h"
#include "usb_otg.h"
#include "gpio.h"

/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */
#include "FreeRTOS.h"
#include "task.h"
#include "FreeRTOS_main.h"
#include "Communication/RS485.h"
#include "LVGL/LCD.h"
#include "board_flash_map.h"   /* MCU_APP_BASE：App 向量表基址（唯一真相源） */
#include "APP/APP_SDTest.h"    /* SD_FEATURE_ENABLE：SD 卡功能总开关 */

/* 1 = 上电先整屏填红 600ms 再起 LVGL；0 = 跳过。
 * 排查黑屏用：看到红说明屏/SPI/初始化都通，问题在 LVGL 那侧。平时设 0。 */
#define LCD_BOOT_SELFTEST   0
/* USER CODE END Includes */

/* Private typedef -----------------------------------------------------------*/
/* USER CODE BEGIN PTD */

/* USER CODE END PTD */

/* Private define ------------------------------------------------------------*/
/* USER CODE BEGIN PD */

/* USER CODE END PD */

/* Private macro -------------------------------------------------------------*/
/* USER CODE BEGIN PM */

/* USER CODE END PM */

/* Private variables ---------------------------------------------------------*/

/* USER CODE BEGIN PV */

/* USER CODE END PV */

/* Private function prototypes -----------------------------------------------*/
void SystemClock_Config(void);
/* USER CODE BEGIN PFP */

/* USER CODE END PFP */

/* Private user code ---------------------------------------------------------*/
/* USER CODE BEGIN 0 */

/* USER CODE END 0 */

/**
  * @brief  The application entry point.
  * @retval int
  */
int main(void)
{

  /* USER CODE BEGIN 1 */
  /* 向量表定位 + 中断总开关。
   * 为什么要有这两句：
   *   - App 链接在 0x08004000，复位后 VTOR 默认还是 0（=0x08000000 的 bootloader 表），
   *     不设的话所有中断都会跑到 bootloader 的向量表里去；
   *   - bootloader 跳过来时这两样已经设好了，这里再设一遍是幂等的；
   *   - 但 App 被单独烧录（不经 bootloader）时，就靠这两句活了。
   * 必须在 HAL_Init 之前 —— 它一开始就会开 SysTick 中断。 */
  SCB->VTOR = MCU_APP_BASE;
  __enable_irq();
  /* USER CODE END 1 */

  /* MCU Configuration--------------------------------------------------------*/

  /* Reset of all peripherals, Initializes the Flash interface and the Systick. */
  HAL_Init();

  /* USER CODE BEGIN Init */

  /* USER CODE END Init */

  /* Configure the system clock */
  SystemClock_Config();

  /* USER CODE BEGIN SysInit */

  /* USER CODE END SysInit */

  /* Initialize all configured peripherals */
  MX_GPIO_Init();
  MX_DMA_Init();
  MX_USART1_UART_Init();
  MX_USART2_UART_Init();
  MX_SPI1_Init();
  MX_SPI2_Init();
  MX_USART3_UART_Init();
  /* 2026-11-29 停用 USB OTG：全工程没有任何 CDC/MSC 应用，纯占 RAM。
   * hpcd_USB_OTG_FS 这个句柄本身就有 1252 字节，加上 usb_otg.o 的代码。
   * CubeMX 重新 Generate 会把这行插回来，看到再注释掉。
   * （若以后要做 USB 虚拟串口，取消注释即可，代码都还在。） */
  // MX_USB_OTG_FS_PCD_Init();
  MX_ADC1_Init();
  MX_USART6_UART_Init();
  /* ★ 这几个外设不在这里初始化 —— 见下方 USER CODE BEGIN 2 的受控调用。
   * 原因：CubeMX 会把它们插在 LCD_Init / RS485_Init 之前，一旦 SD 卡、
   * SDIO 引脚或 LSE 晶振有问题，整机在屏幕还没初始化时就停住，
   * 串口一个字都出不来，现场只能看到"黑屏"，无法定位。
   * 可选外设必须放在主功能之后。
   * 2026-11-28：Generate 又一次取消注释，导致 SDIO 初始化跑两遍、第二次卡死，已恢复。 */
  // MX_SDIO_SD_Init();
  // MX_FATFS_Init();
  // MX_RTC_Init();
  /* USER CODE BEGIN 2 */

  RS485_Init();

  Delay_Init(); /* ★ 必须在 LCD_Init 之前，否则 DWT 没使能 → Delay_Us 死循环 */
  LCD_Init();   /* 只初始化屏，不刷色 */
  printf("[LCD] init done\r\n");

#if LCD_BOOT_SELFTEST
  /* 屏自检：不经过 LVGL，只验证屏 + SPI + 初始化 */
  LCD_Fill(RED);
  printf("[LCD] selftest: fill RED, hold 600ms\r\n");
  Delay_Ms(600);
#endif

  /* ↓↓↓ W5500 初始化：你自己在 W5500.c 里实现后在这里调用 ↓↓↓ */
  /* W5500_Init(); */

#if SD_FEATURE_ENABLE
  /* SD 放在所有主功能之后初始化：屏幕、串口、RS485 都已经就位，
   * 万一下面这条路出问题，至少能看到日志知道卡在哪，而不是黑屏。
   * 顺序不能反：MX_SDIO_SD_Init 先填 hsd 结构体，
   * FATFS_LinkDriver 再把 SD_Driver 挂到 SDPath 上。 */
  printf("[SD] SDIO+FATFS init begin\r\n");
  MX_SDIO_SD_Init();
  MX_FATFS_Init();
  printf("[SD] SDIO+FATFS init done (真正初始化卡要等 f_mount)\r\n");
#endif

  /* ---- RTC 启用（LSE 32.768kHz）----
   * 这里只负责"把 RTC 跑起来 + 给一个兜底时间"。
   * 联网后 ESP12S 任务会用 SNTP 拿到的时间覆盖它（ESP_SyncRtcTime），
   * 所以在网络正常的情况下，rtc.c 里的 RTC_DEF_* 平时用不上。
   * 为什么不在 SystemClock_Config 里配 LSE：
   *   那里失败会走 Error_Handler 直接熔断整机；LSE 是可选项，
   *   起振失败只该跳过 RTC，不该让屏幕和串口一起停摆。
   * osc.PLL.PLLState = RCC_PLL_NONE 绝不能漏：
   *   否则 HAL_RCC_OscConfig 会顺手重配 PLL，把 168MHz 主频搞掉。 */
  {
    RCC_OscInitTypeDef osc = {0};

    osc.OscillatorType = RCC_OSCILLATORTYPE_LSE;
    osc.LSEState       = RCC_LSE_ON;
    osc.PLL.PLLState   = RCC_PLL_NONE;

    if (HAL_RCC_OscConfig(&osc) != HAL_OK)
    {
      printf("[RTC] LSE no start, RTC skipped\r\n");
    }
    else
    {
      uint16_t y = 0;
      uint8_t  mo = 0, da = 0, hh = 0, mi = 0, ss = 0;

      MX_RTC_Init();

      /* 回读一遍：证明 SetTime/SetDate 真的生效，而不是"初始化返回成功"
       * 就以为设上了（HAL 的返回值只代表寄存器写操作完成）。 */
      if (RTC_GetDateTime(&y, &mo, &da, &hh, &mi, &ss, NULL) == HAL_OK)
      {
        printf("[RTC] init ok, now %04u-%02u-%02u %02u:%02u:%02u\r\n",
               y, mo, da, hh, mi, ss);
      }
      else
      {
        printf("[RTC] init ok, but read back failed\r\n");
      }
    }
  }

  /* 启动 FreeRTOS：内部会创建启动任务并调用 vTaskStartScheduler()，
     调度器一旦跑起来就不会再返回这里 */
  freertos_start();

  /* USER CODE END 2 */

  /* Infinite loop */
  /* USER CODE BEGIN WHILE */
  while (1)
  {
    /* USER CODE END WHILE */

    /* USER CODE BEGIN 3 */
  }
  /* USER CODE END 3 */
}

/**
  * @brief System Clock Configuration
  * @retval None
  */
void SystemClock_Config(void)
{
  RCC_OscInitTypeDef RCC_OscInitStruct = {0};
  RCC_ClkInitTypeDef RCC_ClkInitStruct = {0};

  /** Configure the main internal regulator output voltage
  */
  __HAL_RCC_PWR_CLK_ENABLE();
  __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE1);

  /** Initializes the RCC Oscillators according to the specified parameters
  * in the RCC_OscInitTypeDef structure.
  */
  RCC_OscInitStruct.OscillatorType = RCC_OSCILLATORTYPE_HSE;
  RCC_OscInitStruct.HSEState = RCC_HSE_ON;
  RCC_OscInitStruct.PLL.PLLState = RCC_PLL_ON;
  RCC_OscInitStruct.PLL.PLLSource = RCC_PLLSOURCE_HSE;
  RCC_OscInitStruct.PLL.PLLM = 4;
  RCC_OscInitStruct.PLL.PLLN = 168;
  RCC_OscInitStruct.PLL.PLLP = RCC_PLLP_DIV2;
  RCC_OscInitStruct.PLL.PLLQ = 7;
  if (HAL_RCC_OscConfig(&RCC_OscInitStruct) != HAL_OK)
  {
    Error_Handler();
  }

  /** Initializes the CPU, AHB and APB buses clocks
  */
  RCC_ClkInitStruct.ClockType = RCC_CLOCKTYPE_HCLK|RCC_CLOCKTYPE_SYSCLK
                              |RCC_CLOCKTYPE_PCLK1|RCC_CLOCKTYPE_PCLK2;
  RCC_ClkInitStruct.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK;
  RCC_ClkInitStruct.AHBCLKDivider = RCC_SYSCLK_DIV1;
  RCC_ClkInitStruct.APB1CLKDivider = RCC_HCLK_DIV4;
  RCC_ClkInitStruct.APB2CLKDivider = RCC_HCLK_DIV2;

  if (HAL_RCC_ClockConfig(&RCC_ClkInitStruct, FLASH_LATENCY_5) != HAL_OK)
  {
    Error_Handler();
  }
}

/* USER CODE BEGIN 4 */

/*
 * FreeRTOS 钩子函数
 * FreeRTOSConfig.h 中打开了下面四个开关，就必须由用户提供对应实现，
 * 否则链接时会报 L6218E: Undefined symbol（heap_4.o / tasks.o 引用）。
 *
 *   configUSE_IDLE_HOOK              = 1  -> vApplicationIdleHook
 *   configUSE_TICK_HOOK              = 1  -> vApplicationTickHook
 *   configCHECK_FOR_STACK_OVERFLOW   = 2  -> vApplicationStackOverflowHook
 *   configUSE_MALLOC_FAILED_HOOK     = 1  -> vApplicationMallocFailedHook
 */

/* 空闲任务钩子：只在空闲任务运行时被调用。
   空闲任务优先级最低，这里是系统"没事干"的时候。
   不能在这里调用任何会阻塞的 API（vTaskDelay、带超时的队列等）。 */
void vApplicationIdleHook(void)
{
  /* 目前留空。以后可以在这里做低优先级后台工作，
     例如喂看门狗、统计 CPU 空闲率。 */
}

/* 系统节拍钩子：每发生一次 SysTick 中断就会调用一次。
   注意它运行在中断上下文，必须极短，禁止阻塞、禁止打印。 */
void vApplicationTickHook(void)
{
  /* 目前留空。 */
}

/* ------------------------------------------------------------------
 * 故障现场输出：不依赖 printf / heap / 中断，直接轮询 UART1。
 *
 * 为什么不能直接 printf：
 *   栈溢出钩子被调用时，任务的栈已经越界，newlib 的 printf 要几百字节栈，
 *   再压一次就是二次 HardFault，串口还是什么都出不来。
 *   HAL_UART_Transmit 是轮询发送，只用几个局部变量，是这里唯一能用的手段。
 * ------------------------------------------------------------------ */
static void Fault_UartPuts(const char *s)
{
  uint16_t n = 0u;

  if (s == NULL)
  {
    return;
  }

  while (s[n] != '\0')
  {
    n++;
  }

  if (n > 0u)
  {
    (void)HAL_UART_Transmit(&huart1, (uint8_t *)s, n, 200u);
  }
}

/* 栈溢出钩子：configCHECK_FOR_STACK_OVERFLOW = 2 时，
   任务切换过程中检测到栈越界就会进入这里。
   参数 pxTask 是越界任务的句柄，pcTaskName 是它的名字。

   ★ 2026-11-27 修正：原来这里只有 taskDISABLE_INTERRUPTS() + for(;;)，
     结果"加 SD 后上电卡住"时串口一个字都没有，只能靠猜（当时误判成
     SD 初始化卡死，实际是 SDTest 任务 2KB 栈溢出）。
     现在先把任务名打出去，再关中断停机 —— 卡住也能一眼看出是谁。 */
void vApplicationStackOverflowHook(TaskHandle_t pxTask, char *pcTaskName)
{
  (void)pxTask;

  Fault_UartPuts("\r\n!! STACK OVERFLOW: ");
  Fault_UartPuts(pcTaskName);
  Fault_UartPuts(" !!\r\n");

  taskDISABLE_INTERRUPTS();
  for (;;)
  {
  }
}

/* 内存申请失败钩子：pvPortMalloc 返回 NULL 时调用。
   最常见的原因是 heap_4.c 里 ucHeap 数组开小了（configTOTAL_HEAP_SIZE，
   本工程只有 8KB）。 */
void vApplicationMallocFailedHook(void)
{
  Fault_UartPuts("\r\n!! MALLOC FAILED (heap 8KB) !!\r\n");

  taskDISABLE_INTERRUPTS();
  for (;;)
  {
  }
}

/* USER CODE END 4 */

/**
  * @brief  Period elapsed callback in non blocking mode
  * @note   This function is called  when TIM1 interrupt took place, inside
  * HAL_TIM_IRQHandler(). It makes a direct call to HAL_IncTick() to increment
  * a global variable "uwTick" used as application time base.
  * @param  htim : TIM handle
  * @retval None
  */
void HAL_TIM_PeriodElapsedCallback(TIM_HandleTypeDef *htim)
{
  /* USER CODE BEGIN Callback 0 */

  /* USER CODE END Callback 0 */
  if (htim->Instance == TIM1)
  {
    HAL_IncTick();
  }
  /* USER CODE BEGIN Callback 1 */

  /* USER CODE END Callback 1 */
}

/**
  * @brief  This function is executed in case of error occurrence.
  * @retval None
  */
void Error_Handler(void)
{
  /* USER CODE BEGIN Error_Handler_Debug */
  /* User can add his own implementation to report the HAL error return state */
  __disable_irq();
  while (1)
  {
  }
  /* USER CODE END Error_Handler_Debug */
}
#ifdef USE_FULL_ASSERT
/**
  * @brief  Reports the name of the source file and the source line number
  *         where the assert_param error has occurred.
  * @param  file: pointer to the source file name
  * @param  line: assert_param error line source number
  * @retval None
  */
void assert_failed(uint8_t *file, uint32_t line)
{
  /* USER CODE BEGIN 6 */
  /* User can add his own implementation to report the file name and line number,
     ex: printf("Wrong parameters value: file %s on line %d\r\n", file, line) */
  /* USER CODE END 6 */
}
#endif /* USE_FULL_ASSERT */
