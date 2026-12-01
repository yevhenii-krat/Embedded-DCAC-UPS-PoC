/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file           : main.c
  * @brief          : Embedded DC/AC UPS PoC - HIP4081A - 12 V RMS nominal / supervised low-voltage bench
  *
  * STM32L476RG / NUCLEO-L476RG
  * USART2 115200 8N1 -> ST-LINK VCP / PowerShell
  * USART3 9600 8N1  -> JBD BMS
  *   TX PC10: repaired isolated transmitter to JBD_RXD
  *   RX PC11: through optocoupler, RX inversion ENABLED in CubeMX
  * TIM1 center-aligned complementary PWM -> HIP4081A
  * PB10 BRIDGE_EN: HIGH enables bridge path
  * PB5  CHG_CTRL : HIGH enables LTC4359 input/charge path
  * PC12 BUT_CTRL : bistable switch, active LOW
  *
  * IMPORTANT:
  * - PoC firmware for supervised low-voltage commissioning only.
  * - This build can assert BRIDGE_EN. Disconnect the transformer,
  *   use a current-limited test supply and verify the hardware shutdown
  *   and isolation before loading this build. Charging stays inhibited.
 * - Direct TX bypass defeats the isolation boundary. Do not energize
 *   power stage or charger with the bypass in place.
  * - No closed-loop 230 V output feedback exists in the hardware.
  * - External laboratory supply must provide the Li-ion CV/CC limits.
  ******************************************************************************
  */
/* USER CODE END Header */

/* Includes ------------------------------------------------------------------*/
#include "main.h"
#include "tim.h"
#include "usart.h"
#include "gpio.h"

/* USER CODE BEGIN Includes */
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
/* USER CODE END Includes */

/* Private typedef -----------------------------------------------------------*/
/* USER CODE BEGIN PTD */
typedef struct
{
    bool valid;
    uint32_t last_ok_ms;
    uint16_t pack_mv;
    int32_t current_ma;
    uint16_t protection;
    uint8_t soc;
    uint8_t mos;
    uint8_t cells;
} BMS_State;
/* USER CODE END PTD */

/* Private define ------------------------------------------------------------*/
/* USER CODE BEGIN PD */

/* JBD */
#define JBD_MAX_PAYLOAD               64U
#define BMS_POLL_MS                 1000U
#define BMS_STALE_MS                3000U

/* BENCH BUILD ONLY: requires repaired isolated TX, verified hardware
   shutdown, current-limited supply and disconnected transformer.
   Use 0 for logic-only testing if any prerequisite is not satisfied. */
#define POWER_STAGE_COMMISSIONED       1U
/* Independent authorization: external CV/CC and input path must be verified. */
#define CHARGE_PATH_COMMISSIONED       0U

/* 7S supervisory limits. BMS hardware remains the primary battery protection. */
#define PACK_MIN_RUN_MV            22400U
#define PACK_MAX_RUN_MV            29200U
#define CHG_MAX_PACK_MV            29200U

/* A positive JBD current means charging. Ignore tiny zero-current noise. */
#define CHARGING_THRESHOLD_MA         50L

/* TIM1 / SPWM - must match CubeMX. */
#define PWM_EXPECTED_ARR             2000U
#define PWM_EXPECTED_PSC                0U
#define PWM_EXPECTED_RCR                1U
#define SPWM_SWITCH_HZ              20000U
#define SPWM_OUT_HZ                    50U
#define SPWM_SAMPLES          (SPWM_SWITCH_HZ / SPWM_OUT_HZ)

/* 12 V / 230 V transformer primary feed-forward target.
   No 230 V feedback exists, so this is not precision regulation. */
#define PRIMARY_RMS_TARGET_MV        12000U
#define MODULATION_MAX_PERMILLE        820U
#define MOD_RAMP_STEP_PER_10MS           5U

#define BUTTON_DEBOUNCE_MS              30U
#define STATUS_PRINT_MS                5000U

/* USER CODE END PD */

/* Private macro -------------------------------------------------------------*/
/* USER CODE BEGIN PM */
#define CHARGE_MOS_ON(mos_)     (((mos_) & 0x01U) != 0U)
#define DISCHARGE_MOS_ON(mos_)  (((mos_) & 0x02U) != 0U)
/* USER CODE END PM */

/* Private variables ---------------------------------------------------------*/
/* USER CODE BEGIN PV */
static BMS_State g_bms = {0};

static GPIO_PinState g_button_raw = GPIO_PIN_SET;
static GPIO_PinState g_button_state = GPIO_PIN_SET;
static uint32_t g_button_change_ms = 0U;

static uint32_t g_last_bms_poll_ms = 0U;
static uint32_t g_last_status_ms = 0U;
static uint32_t g_last_ramp_ms = 0U;

static bool g_pwm_ready = false;
static bool g_bridge_enabled = false;
static bool g_charge_enabled = false;
static volatile bool g_pwm_active = false;
static volatile bool g_isr_stop = false;
static volatile uint32_t g_last_valid_for_isr = 0U;
static bool g_seen_off = false;
static bool g_trip_latched = false;
static const char *g_bms_error = "oczekiwanie na pierwsza ramke";
static const char *g_bridge_reason = "start";

static volatile uint16_t g_mod_target_permille = 0U;
static volatile uint16_t g_mod_actual_permille = 0U;
static volatile uint16_t g_spwm_index = 0U;
static volatile uint32_t g_pwm_updates = 0U;
static const int16_t g_sine_lut[SPWM_SAMPLES] =
{
    0, 515, 1029, 1544, 2057, 2571, 3084, 3596, 4107, 4617,
    5126, 5634, 6140, 6645, 7148, 7649, 8149, 8646, 9142, 9635,
    10126, 10614, 11099, 11582, 12062, 12539, 13013, 13484, 13952, 14415,
    14876, 15333, 15786, 16235, 16680, 17121, 17557, 17990, 18418, 18841,
    19260, 19674, 20083, 20487, 20886, 21280, 21669, 22053, 22431, 22803,
    23170, 23531, 23886, 24235, 24579, 24916, 25247, 25572, 25891, 26203,
    26509, 26808, 27101, 27387, 27666, 27938, 28204, 28462, 28714, 28958,
    29196, 29426, 29648, 29864, 30072, 30273, 30466, 30652, 30830, 31000,
    31163, 31318, 31466, 31606, 31738, 31862, 31978, 32086, 32187, 32279,
    32364, 32440, 32509, 32569, 32622, 32666, 32702, 32731, 32751, 32763,
    32767, 32763, 32751, 32731, 32702, 32666, 32622, 32569, 32509, 32440,
    32364, 32279, 32187, 32086, 31978, 31862, 31738, 31606, 31466, 31318,
    31163, 31000, 30830, 30652, 30466, 30273, 30072, 29864, 29648, 29426,
    29196, 28958, 28714, 28462, 28204, 27938, 27666, 27387, 27101, 26808,
    26509, 26203, 25891, 25572, 25247, 24916, 24579, 24235, 23886, 23531,
    23170, 22803, 22431, 22053, 21669, 21280, 20886, 20487, 20083, 19674,
    19260, 18841, 18418, 17990, 17557, 17121, 16680, 16235, 15786, 15333,
    14876, 14415, 13952, 13484, 13013, 12539, 12062, 11582, 11099, 10614,
    10126, 9635, 9142, 8646, 8149, 7649, 7148, 6645, 6140, 5634,
    5126, 4617, 4107, 3596, 3084, 2571, 2057, 1544, 1029, 515,
    0, -515, -1029, -1544, -2057, -2571, -3084, -3596, -4107, -4617,
    -5126, -5634, -6140, -6645, -7148, -7649, -8149, -8646, -9142, -9635,
    -10126, -10614, -11099, -11582, -12062, -12539, -13013, -13484, -13952, -14415,
    -14876, -15333, -15786, -16235, -16680, -17121, -17557, -17990, -18418, -18841,
    -19260, -19674, -20083, -20487, -20886, -21280, -21669, -22053, -22431, -22803,
    -23170, -23531, -23886, -24235, -24579, -24916, -25247, -25572, -25891, -26203,
    -26509, -26808, -27101, -27387, -27666, -27938, -28204, -28462, -28714, -28958,
    -29196, -29426, -29648, -29864, -30072, -30273, -30466, -30652, -30830, -31000,
    -31163, -31318, -31466, -31606, -31738, -31862, -31978, -32086, -32187, -32279,
    -32364, -32440, -32509, -32569, -32622, -32666, -32702, -32731, -32751, -32763,
    -32767, -32763, -32751, -32731, -32702, -32666, -32622, -32569, -32509, -32440,
    -32364, -32279, -32187, -32086, -31978, -31862, -31738, -31606, -31466, -31318,
    -31163, -31000, -30830, -30652, -30466, -30273, -30072, -29864, -29648, -29426,
    -29196, -28958, -28714, -28462, -28204, -27938, -27666, -27387, -27101, -26808,
    -26509, -26203, -25891, -25572, -25247, -24916, -24579, -24235, -23886, -23531,
    -23170, -22803, -22431, -22053, -21669, -21280, -20886, -20487, -20083, -19674,
    -19260, -18841, -18418, -17990, -17557, -17121, -16680, -16235, -15786, -15333,
    -14876, -14415, -13952, -13484, -13013, -12539, -12062, -11582, -11099, -10614,
    -10126, -9635, -9142, -8646, -8149, -7649, -7148, -6645, -6140, -5634,
    -5126, -4617, -4107, -3596, -3084, -2571, -2057, -1544, -1029, -515
};

static uint32_t g_filtered_pack_mv = 0U;
/* USER CODE END PV */

/* Private function prototypes -----------------------------------------------*/
void SystemClock_Config(void);

/* USER CODE BEGIN PFP */
static void Print(const char *text);
static uint16_t U16BE(const uint8_t *p);
static bool JBD_ReadBasic(void);
static void BMS_Service(void);
static bool BMS_DataFresh(void);
static bool BMS_AllowsBridge(void);
static bool BMS_AllowsCharge(void);

static bool PWM_ConfigLooksCorrect(void);
static bool PWM_StartOutputs(void);
static uint16_t Scalar_ModulationFromBattery(uint32_t pack_mv);
static void Modulation_Service(void);

static void Bridge_Set(bool enable);
static void ChargePath_Set(bool enable);
static void Button_Service(void);
static bool User_InverterRequested(void);
static void Control_Service(void);
static void Status_Print(void);
/* USER CODE END PFP */

/* Private user code ---------------------------------------------------------*/
/* USER CODE BEGIN 0 */

static void Print(const char *text)
{
    HAL_UART_Transmit(&huart2, (uint8_t *)text,
                      (uint16_t)strlen(text), 200U);
}

static uint16_t U16BE(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

/* Read JBD register 0x03 only.
   Request:  DD A5 03 00 FF FD 77
   Response: DD 03 STATUS LEN DATA... CHECK_H CHECK_L 77
*/
static bool JBD_ReadBasic(void)
{
    static const uint8_t command[7] =
    {
        0xDD, 0xA5, 0x03, 0x00, 0xFF, 0xFD, 0x77
    };

    uint8_t header[4] = {0};
    uint8_t tail[JBD_MAX_PAYLOAD + 3U] = {0};
    uint8_t byte = 0U;
    uint8_t found = 0U;
    HAL_StatusTypeDef status;
    uint32_t start;

    /* Proven polling sequence from the earlier working JBD diagnostic. */
    status = HAL_UART_Transmit(&huart3,
                               (uint8_t *)command,
                               sizeof(command),
                               100U);
    if (status != HAL_OK)
    {
        g_bms_error = "blad TX USART3";
        return false;
    }

    start = HAL_GetTick();

    while ((HAL_GetTick() - start) < 400U)
    {
        status = HAL_UART_Receive(&huart3, &byte, 1U, 20U);

        if (status == HAL_OK)
        {
            if (byte == 0xDDU)
            {
                found = 1U;
                break;
            }
        }
        else if (status != HAL_TIMEOUT)
        {
            g_bms_error = "blad RX USART3";
            return false;
        }
    }

    if (!found)
    {
        g_bms_error = "TIMEOUT 0xDD";
        return false;
    }

    header[0] = 0xDDU;

    status = HAL_UART_Receive(&huart3, &header[1], 3U, 150U);
    if (status != HAL_OK)
    {
        g_bms_error = "incomplete header";
        return false;
    }

    if (header[1] != 0x03U || header[3] > JBD_MAX_PAYLOAD)
    {
        g_bms_error = "niepoprawny naglowek";
        return false;
    }

    const uint8_t len = header[3];

    status = HAL_UART_Receive(&huart3, tail, (uint16_t)(len + 3U), 250U);
    if (status != HAL_OK)
    {
        g_bms_error = "incomplete payload";
        return false;
    }

    if (tail[len + 2U] != 0x77U)
    {
        g_bms_error = "brak 0x77";
        return false;
    }

    uint32_t sum = (uint32_t)header[2] + (uint32_t)len;
    for (uint8_t i = 0U; i < len; ++i)
        sum += tail[i];

    const uint16_t expected = (uint16_t)(0U - sum);
    const uint16_t received = U16BE(&tail[len]);

    if (expected != received)
    {
        g_bms_error = "checksum";
        return false;
    }

    if (header[2] != 0x00U || len < 22U)
    {
        g_bms_error = "status/length BMS";
        return false;
    }

    const uint16_t raw_v = U16BE(&tail[0]);
    const int16_t raw_i = (int16_t)U16BE(&tail[2]);

    if (raw_v > 6553U)
    {
        g_bms_error = "niepoprawne napiecie";
        return false;
    }
    g_bms.pack_mv = (uint16_t)(raw_v * 10U);
    g_bms.current_ma = (int32_t)raw_i * 10L;
    g_bms.protection = U16BE(&tail[16]);
    g_bms.soc = tail[19];
    g_bms.mos = tail[20];
    g_bms.cells = tail[21];
    g_bms.valid = true;
    g_bms.last_ok_ms = HAL_GetTick();
    g_last_valid_for_isr = g_bms.last_ok_ms;

    if (g_filtered_pack_mv == 0U)
        g_filtered_pack_mv = g_bms.pack_mv;
    else
        g_filtered_pack_mv = (7U * g_filtered_pack_mv + g_bms.pack_mv) / 8U;

    g_bms_error = "OK";
    return true;
}

static void BMS_Service(void)
{
    if ((uint32_t)(HAL_GetTick() - g_last_bms_poll_ms) >= BMS_POLL_MS)
    {
        (void)JBD_ReadBasic();
        /* Capture time AFTER the blocking transaction. Never compare a time
           captured before the read with the newer last_ok_ms. */
        g_last_bms_poll_ms = HAL_GetTick();
    }
    /* valid means a valid frame was received at least once. Freshness is
       calculated separately; a failed poll cannot overwrite the last frame. */
}

static bool BMS_DataFresh(void)
{
    if (!g_bms.valid)
        return false;

    return ((HAL_GetTick() - g_bms.last_ok_ms) <= BMS_STALE_MS);
}

/* Minimal bridge interlocks. No cell-0x04 dependency. */
static bool BMS_AllowsBridge(void)
{
    if (!BMS_DataFresh())
        return false;

    if (g_bms.cells != 7U)
        return false;

    if (g_bms.protection != 0U)
        return false;

    if (!DISCHARGE_MOS_ON(g_bms.mos))
        return false;

    if (g_bms.pack_mv < PACK_MIN_RUN_MV || g_bms.pack_mv > PACK_MAX_RUN_MV)
        return false;

    return true;
}

static bool BMS_AllowsCharge(void)
{
    if (!BMS_DataFresh())
        return false;

    if (g_bms.cells != 7U)
        return false;

    if (g_bms.protection != 0U)
        return false;

    if (!CHARGE_MOS_ON(g_bms.mos))
        return false;

    if (g_bms.pack_mv >= CHG_MAX_PACK_MV)
        return false;

    return true;
}



static bool PWM_ConfigLooksCorrect(void)
{
    if (htim1.Instance != TIM1 ||
        htim1.Init.Prescaler != PWM_EXPECTED_PSC ||
        htim1.Init.Period != PWM_EXPECTED_ARR ||
        htim1.Init.RepetitionCounter != PWM_EXPECTED_RCR ||
        htim1.Init.CounterMode != TIM_COUNTERMODE_CENTERALIGNED1 ||
        (TIM1->BDTR & 0xFFU) != 80U)
        return false;
    if ((TIM1->CCMR1 & (TIM_CCMR1_OC1PE | TIM_CCMR1_OC2PE)) !=
                     (TIM_CCMR1_OC1PE | TIM_CCMR1_OC2PE))
        return false;
    return true;
}

static bool PWM_StartOutputs(void)
{
    const uint32_t center = __HAL_TIM_GET_AUTORELOAD(&htim1) / 2U;
    if (!PWM_ConfigLooksCorrect()) return false;
    __HAL_TIM_DISABLE_IT(&htim1, TIM_IT_UPDATE);
    __HAL_TIM_SET_COMPARE(&htim1, TIM_CHANNEL_1, center);
    __HAL_TIM_SET_COMPARE(&htim1, TIM_CHANNEL_2, center);
    if (HAL_TIM_PWM_Start(&htim1, TIM_CHANNEL_1) != HAL_OK) return false;
    if (HAL_TIMEx_PWMN_Start(&htim1, TIM_CHANNEL_1) != HAL_OK) return false;
    if (HAL_TIM_PWM_Start(&htim1, TIM_CHANNEL_2) != HAL_OK) return false;
    if (HAL_TIMEx_PWMN_Start(&htim1, TIM_CHANNEL_2) != HAL_OK) return false;
    __HAL_TIM_CLEAR_FLAG(&htim1, TIM_FLAG_UPDATE);
    return true;
}

/* Full-bridge feed-forward:
   Vprimary_rms ~= Vdc * modulation / sqrt(2)
*/
static uint16_t Scalar_ModulationFromBattery(uint32_t pack_mv)
{
    if (pack_mv == 0U)
        return 0U;

    uint32_t m = ((uint32_t)PRIMARY_RMS_TARGET_MV * 1414U) / pack_mv;

    if (m > MODULATION_MAX_PERMILLE)
        m = MODULATION_MAX_PERMILLE;

    return (uint16_t)m;
}

static void Modulation_Service(void)
{
    const uint32_t now = HAL_GetTick();

    if ((now - g_last_ramp_ms) < 10U)
        return;

    g_last_ramp_ms = now;

    uint16_t target = 0U;

    if (g_pwm_active && g_filtered_pack_mv > 0U)
        target = Scalar_ModulationFromBattery(g_filtered_pack_mv);

    g_mod_target_permille = target;

    if (g_mod_actual_permille < target)
    {
        uint16_t next = (uint16_t)(g_mod_actual_permille + MOD_RAMP_STEP_PER_10MS);
        g_mod_actual_permille = (next > target) ? target : next;
    }
    else if (g_mod_actual_permille > target)
    {
        if (g_mod_actual_permille > MOD_RAMP_STEP_PER_10MS)
            g_mod_actual_permille -= MOD_RAMP_STEP_PER_10MS;
        else
            g_mod_actual_permille = 0U;

        if (g_mod_actual_permille < target)
            g_mod_actual_permille = target;
    }
}

static void Bridge_Set(bool enable)
{
    const uint32_t center = __HAL_TIM_GET_AUTORELOAD(&htim1) / 2U;
    if (enable)
    {
        if (!g_pwm_ready || g_pwm_active) return;
        g_spwm_index = 0U;
        g_pwm_updates = 0U;
        g_mod_actual_permille = 0U;
        g_mod_target_permille = 0U;
        /* Gate driver is inhibited before all four channels are prepared. */
        HAL_GPIO_WritePin(BRIDGE_EN_GPIO_Port, BRIDGE_EN_Pin, GPIO_PIN_RESET);
        if (!PWM_StartOutputs())
        {
            g_pwm_ready = false;
            Bridge_Set(false);
            return;
        }
        g_isr_stop = false;
        g_pwm_active = true;
        __HAL_TIM_CLEAR_FLAG(&htim1, TIM_FLAG_UPDATE);
        __HAL_TIM_ENABLE_IT(&htim1, TIM_IT_UPDATE);

        /* Confirm that the update ISR actually executes BEFORE any driver
           enable. Equal phase duty initially commands zero differential
           voltage. HIP4081A provides its own refresh pulse on DIS release. */
        uint32_t start = HAL_GetTick();
        while (g_pwm_updates < 4U && !g_isr_stop &&
               (uint32_t)(HAL_GetTick() - start) < 10U)
        {
            HAL_Delay(1U);
        }
        if (g_pwm_updates < 4U || g_isr_stop ||
            (TIM1->BDTR & TIM_BDTR_MOE) == 0U ||
            (TIM1->CR1 & TIM_CR1_CEN) == 0U ||
            (TIM1->CCER & (TIM_CCER_CC1E | TIM_CCER_CC1NE |
                           TIM_CCER_CC2E | TIM_CCER_CC2NE)) !=
                          (TIM_CCER_CC1E | TIM_CCER_CC1NE |
                           TIM_CCER_CC2E | TIM_CCER_CC2NE))
        {
            g_pwm_ready = false;
            Bridge_Set(false);
            return;
        }
#if POWER_STAGE_COMMISSIONED
        /* Only after the physical isolation and protection checks described
           in the header. This is not a bypass of HIP4081A DIS or ACS711. */
        uint32_t primask = __get_PRIMASK();
        __disable_irq();
        if (!g_isr_stop && BMS_AllowsBridge() &&
            HAL_GPIO_ReadPin(BUT_CTRL_GPIO_Port, BUT_CTRL_Pin) == GPIO_PIN_RESET)
        {
            HAL_GPIO_WritePin(BRIDGE_EN_GPIO_Port, BRIDGE_EN_Pin, GPIO_PIN_SET);
            g_bridge_enabled = true;
        }
        __set_PRIMASK(primask);
        if (!g_bridge_enabled)
        {
            Bridge_Set(false);
            return;
        }
#endif
        HAL_GPIO_WritePin(LD2_GPIO_Port, LD2_Pin, GPIO_PIN_SET);
    }
    else
    {
        HAL_GPIO_WritePin(BRIDGE_EN_GPIO_Port, BRIDGE_EN_Pin, GPIO_PIN_RESET);
        HAL_GPIO_WritePin(LD2_GPIO_Port, LD2_Pin, GPIO_PIN_RESET);
        g_bridge_enabled = false;
        g_pwm_active = false;
        g_mod_target_permille = 0U;
        g_mod_actual_permille = 0U;
        __HAL_TIM_DISABLE_IT(&htim1, TIM_IT_UPDATE);
        __HAL_TIM_CLEAR_FLAG(&htim1, TIM_FLAG_UPDATE);
        /* Stop all four outputs, including partially started channels. */
        (void)HAL_TIMEx_PWMN_Stop(&htim1, TIM_CHANNEL_1);
        (void)HAL_TIMEx_PWMN_Stop(&htim1, TIM_CHANNEL_2);
        (void)HAL_TIM_PWM_Stop(&htim1, TIM_CHANNEL_1);
        (void)HAL_TIM_PWM_Stop(&htim1, TIM_CHANNEL_2);
        __HAL_TIM_MOE_DISABLE(&htim1);
        __HAL_TIM_SET_COMPARE(&htim1, TIM_CHANNEL_1, center);
        __HAL_TIM_SET_COMPARE(&htim1, TIM_CHANNEL_2, center);
    }
}

static void ChargePath_Set(bool enable)
{
#if !POWER_STAGE_COMMISSIONED || !CHARGE_PATH_COMMISSIONED
    enable = false;
#endif
    HAL_GPIO_WritePin(CHG_CTRL_GPIO_Port, CHG_CTRL_Pin,
                      enable ? GPIO_PIN_SET : GPIO_PIN_RESET);
    g_charge_enabled = enable;
}

static void Button_Service(void)
{
    const GPIO_PinState raw = HAL_GPIO_ReadPin(BUT_CTRL_GPIO_Port, BUT_CTRL_Pin);
    const uint32_t now = HAL_GetTick();

    if (raw != g_button_raw)
    {
        g_button_raw = raw;
        g_button_change_ms = now;
    }

    if ((now - g_button_change_ms) >= BUTTON_DEBOUNCE_MS &&
        g_button_state != g_button_raw)
    {
        g_button_state = g_button_raw;
    }
}

static bool User_InverterRequested(void)
{
    /* Bistable switch active LOW. */
    return (g_button_state == GPIO_PIN_RESET);
}

static void Control_Service(void)
{
    const bool request = User_InverterRequested();
    const bool permitted = BMS_AllowsBridge();
    ChargePath_Set(BMS_AllowsCharge());

    /* Require OFF once after boot, and after a BMS trip. */
    if (!request)
    {
        g_seen_off = true;
        g_trip_latched = false;
        g_isr_stop = false;
        if (g_pwm_active || g_bridge_enabled) Bridge_Set(false);
        g_bridge_reason = "przycisk OFF";
        return;
    }
    if ((!permitted && g_pwm_active) || g_isr_stop) g_trip_latched = true;
    if (!g_seen_off) g_bridge_reason = "najpierw przelacz na OFF";
    else if (g_trip_latched) g_bridge_reason = "blokada BMS - przelacz OFF";
    else if (!g_pwm_ready) g_bridge_reason = "konfiguracja TIM1";
    else if (!BMS_DataFresh()) g_bridge_reason = "brak aktualnej ramki BMS";
    else if (!permitted) g_bridge_reason = "warunki ochronne BMS";
    else
    {
        Bridge_Set(true);
        g_bridge_reason = g_pwm_active ? "OK" : "blad startu TIM1";
        return;
    }
    if (g_pwm_active || g_bridge_enabled) Bridge_Set(false);
}

static void Status_Print(void)
{
    const uint32_t now = HAL_GetTick();
    char s[320];
    if ((uint32_t)(now - g_last_status_ms) < STATUS_PRINT_MS) return;
    g_last_status_ms = now;

    if (BMS_DataFresh())
    {
        snprintf(s, sizeof(s), "\r\nNapiecie baterii: %u.%02u V\r\n",
                 (unsigned)(g_bms.pack_mv / 1000U),
                 (unsigned)((g_bms.pack_mv % 1000U) / 10U));
        Print(s);
        Print(g_bms.current_ma > CHARGING_THRESHOLD_MA ?
              "Ladowanie: LADOWANY\r\n" : "Ladowanie: NIE LADOWANY\r\n");
    }
    else
    {
        if (g_bms.valid)
            snprintf(s, sizeof(s), "\r\nNapiecie baterii: %u.%02u V (OSTATNIE, NIEAKTUALNE; %s)\r\n",
                     (unsigned)(g_bms.pack_mv / 1000U),
                     (unsigned)((g_bms.pack_mv % 1000U) / 10U), g_bms_error);
        else
            snprintf(s, sizeof(s), "\r\nNapiecie baterii: BRAK DANYCH (%s)\r\n", g_bms_error);
        Print(s);
        Print("Ladowanie: NIEZNANE\r\n");
    }
    const uint32_t estimate_mv = g_bridge_enabled && !g_isr_stop && BMS_DataFresh() ?
        ((uint32_t)g_bms.pack_mv * (uint32_t)g_mod_actual_permille) / 1414U : 0U;
    snprintf(s, sizeof(s),
             "Mostek H: %s | J4 est=%u.%02u Vrms (nie pomiar) | PB10=%u MOE=%u CEN=%u IRQ=%lu CCR1=%lu CCR2=%lu\r\n",
             g_isr_stop ? "STOP ochronny" :
             g_bridge_enabled ? "ENABLE zadany, 50 Hz (DIS/FAULT nieodczytywane)" :
             g_pwm_active ? "TEST SPWM - HIP ZABLOKOWANY" : g_bridge_reason,
             (unsigned)(estimate_mv / 1000U),
             (unsigned)((estimate_mv % 1000U) / 10U),
             (unsigned)(HAL_GPIO_ReadPin(BRIDGE_EN_GPIO_Port, BRIDGE_EN_Pin) == GPIO_PIN_SET),
             (unsigned)((TIM1->BDTR & TIM_BDTR_MOE) != 0U),
             (unsigned)((TIM1->CR1 & TIM_CR1_CEN) != 0U),
             (unsigned long)g_pwm_updates,
             (unsigned long)TIM1->CCR1, (unsigned long)TIM1->CCR2);
    Print(s);
}

/* TIM1 update callback: SPWM 20 kHz carrier / 50 Hz reference. */
void HAL_TIM_PeriodElapsedCallback(TIM_HandleTypeDef *htim)
{
    if (htim->Instance != TIM1 || !g_pwm_active)
        return;
    if (g_isr_stop ||
        HAL_GPIO_ReadPin(BUT_CTRL_GPIO_Port, BUT_CTRL_Pin) == GPIO_PIN_SET ||
        (uint32_t)(HAL_GetTick() - g_last_valid_for_isr) > BMS_STALE_MS)
    {
        HAL_GPIO_WritePin(BRIDGE_EN_GPIO_Port, BRIDGE_EN_Pin, GPIO_PIN_RESET);
        CLEAR_BIT(htim1.Instance->BDTR, TIM_BDTR_MOE);
        g_isr_stop = true;
        return;
    }

    const uint32_t arr = __HAL_TIM_GET_AUTORELOAD(&htim1);
    const int32_t center = (int32_t)(arr / 2U);
    const int32_t sine = (int32_t)g_sine_lut[g_spwm_index];
    const int32_t mod = (int32_t)g_mod_actual_permille;

    const int32_t amplitude = (center * mod) / 1000;
    const int32_t delta = (amplitude * sine) / 32767;

    int32_t ccr_a = center + delta;
    int32_t ccr_b = center - delta;

    if (ccr_a < 2) ccr_a = 2;
    if (ccr_a > (int32_t)arr - 2) ccr_a = (int32_t)arr - 2;
    if (ccr_b < 2) ccr_b = 2;
    if (ccr_b > (int32_t)arr - 2) ccr_b = (int32_t)arr - 2;

    __HAL_TIM_SET_COMPARE(&htim1, TIM_CHANNEL_1, (uint32_t)ccr_a);
    __HAL_TIM_SET_COMPARE(&htim1, TIM_CHANNEL_2, (uint32_t)ccr_b);

    g_pwm_updates++;
    g_spwm_index++;
    if (g_spwm_index >= SPWM_SAMPLES)
        g_spwm_index = 0U;
}

/* USER CODE END 0 */

/**
  * @brief  The application entry point.
  * @retval int
  */
int main(void)
{
    /* USER CODE BEGIN 1 */
    /* USER CODE END 1 */

    HAL_Init();

    /* USER CODE BEGIN Init */
    /* USER CODE END Init */

    SystemClock_Config();

    /* USER CODE BEGIN SysInit */
    /* USER CODE END SysInit */

    MX_GPIO_Init();
    MX_TIM1_Init();
    MX_USART2_UART_Init();
    MX_USART3_UART_Init();

    /* USER CODE BEGIN 2 */

    /* Safe startup state. */
    HAL_GPIO_WritePin(BRIDGE_EN_GPIO_Port, BRIDGE_EN_Pin, GPIO_PIN_RESET);
    HAL_GPIO_WritePin(CHG_CTRL_GPIO_Port, CHG_CTRL_Pin, GPIO_PIN_RESET);
    HAL_GPIO_WritePin(LD2_GPIO_Port, LD2_Pin, GPIO_PIN_RESET);

    g_bridge_enabled = false;
    g_charge_enabled = false;

    g_button_raw = HAL_GPIO_ReadPin(BUT_CTRL_GPIO_Port, BUT_CTRL_Pin);
    g_button_state = g_button_raw;
    g_button_change_ms = HAL_GetTick();

    g_pwm_ready = PWM_ConfigLooksCorrect();
    g_last_bms_poll_ms = HAL_GetTick() - BMS_POLL_MS;

    Print("\r\nUPS PoC START - HIP4081A 12V BENCH\r\n");
#if !POWER_STAGE_COMMISSIONED
    Print("TEST LOGIKI: BRIDGE_EN i CHG_CTRL pozostaja LOW\r\n");
#else
    Print("TEST NISKONAPIECIOWY: transformator odlaczony, izolacja i zabezpieczenia sprawdzone.\r\n");
#endif
    Print("Przycisk LOW = zadanie SPWM, HIGH = OFF\r\n");
    Print("Status co 5 sekund.\r\n");

    if (!g_pwm_ready)
        Print("BLAD: TIM1/PWM - mostek pozostaje WYLACZONY\r\n");

    /* USER CODE END 2 */

    /* Infinite loop */
    /* USER CODE BEGIN WHILE */
    while (1)
    {
        /* USER CODE END WHILE */

        /* USER CODE BEGIN 3 */
        Button_Service();
        Control_Service();
        BMS_Service();
        Button_Service();
        Control_Service();
        Modulation_Service();
        Status_Print();

        HAL_Delay(2U);
        /* USER CODE END 3 */
    }
}

/**
  * @brief System Clock Configuration
  * @retval None
  */
void SystemClock_Config(void)
{
    RCC_OscInitTypeDef RCC_OscInitStruct = {0};
    RCC_ClkInitTypeDef RCC_ClkInitStruct = {0};

    if (HAL_PWREx_ControlVoltageScaling(PWR_REGULATOR_VOLTAGE_SCALE1) != HAL_OK)
    {
        Error_Handler();
    }

    RCC_OscInitStruct.OscillatorType = RCC_OSCILLATORTYPE_HSI;
    RCC_OscInitStruct.HSIState = RCC_HSI_ON;
    RCC_OscInitStruct.HSICalibrationValue = RCC_HSICALIBRATION_DEFAULT;
    RCC_OscInitStruct.PLL.PLLState = RCC_PLL_ON;
    RCC_OscInitStruct.PLL.PLLSource = RCC_PLLSOURCE_HSI;
    RCC_OscInitStruct.PLL.PLLM = 1;
    RCC_OscInitStruct.PLL.PLLN = 10;
    RCC_OscInitStruct.PLL.PLLP = RCC_PLLP_DIV7;
    RCC_OscInitStruct.PLL.PLLQ = RCC_PLLQ_DIV2;
    RCC_OscInitStruct.PLL.PLLR = RCC_PLLR_DIV2;

    if (HAL_RCC_OscConfig(&RCC_OscInitStruct) != HAL_OK)
    {
        Error_Handler();
    }

    RCC_ClkInitStruct.ClockType = RCC_CLOCKTYPE_HCLK |
                                  RCC_CLOCKTYPE_SYSCLK |
                                  RCC_CLOCKTYPE_PCLK1 |
                                  RCC_CLOCKTYPE_PCLK2;
    RCC_ClkInitStruct.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK;
    RCC_ClkInitStruct.AHBCLKDivider = RCC_SYSCLK_DIV1;
    RCC_ClkInitStruct.APB1CLKDivider = RCC_HCLK_DIV1;
    RCC_ClkInitStruct.APB2CLKDivider = RCC_HCLK_DIV1;

    if (HAL_RCC_ClockConfig(&RCC_ClkInitStruct, FLASH_LATENCY_4) != HAL_OK)
    {
        Error_Handler();
    }
}

/* USER CODE BEGIN 4 */
/* USER CODE END 4 */

/**
  * @brief  This function is executed in case of error occurrence.
  * @retval None
  */
void Error_Handler(void)
{
    /* USER CODE BEGIN Error_Handler_Debug */
    HAL_GPIO_WritePin(BRIDGE_EN_GPIO_Port, BRIDGE_EN_Pin, GPIO_PIN_RESET);
    HAL_GPIO_WritePin(CHG_CTRL_GPIO_Port, CHG_CTRL_Pin, GPIO_PIN_RESET);
    __disable_irq();
    while (1)
    {
    }
    /* USER CODE END Error_Handler_Debug */
}

#ifdef USE_FULL_ASSERT
void assert_failed(uint8_t *file, uint32_t line)
{
    /* USER CODE BEGIN 6 */
    (void)file;
    (void)line;
    /* USER CODE END 6 */
}
#endif /* USE_FULL_ASSERT */
