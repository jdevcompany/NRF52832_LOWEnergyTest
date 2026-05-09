/**
 * nRF52832 + SPS30 5s/5s Power-Cycle Test (LCN-100)
 *
 * Cycle:
 *   [Sleep 5s, SPS30 OFF, MCU System ON sleep]
 *   [Operate 5s, SPS30 PWR=ON + Start Measurement, MCU sleeps until cycle end]
 *
 * Pin map (LCN-100):
 *   P0.05  I2C SDA
 *   P0.06  I2C SCL
 *   P0.08  SPS30 PWR (Active High)
 *
 * Build: pca10040/blank/ses (no SoftDevice, no SDK libs).
 */

#include <stdint.h>
#include <stdbool.h>
#include "nrf.h"

/* ==================== Board pinout (LCN-100) ==================== */
#define I2C_SDA_PIN         5
#define I2C_SCL_PIN         6
#define SPS30_PWR_PIN       8

/* ==================== SPS30 ==================== */
#define SPS30_I2C_ADDR      0x69

/* Start Measurement, mode=float (0x0300). 5 bytes: cmd[2] + arg[2] + CRC.
 * CRC-8 poly=0x31, init=0xFF over (0x03,0x00) = 0xAC.
 * !! const 금지 !! TWIM EasyDMA는 flash(.rodata) 주소를 못 읽으므로
 * 반드시 RAM(.data 섹션)에 위치해야 함. const를 붙이면 flash로 가서 전송 실패. */
static uint8_t sps30_cmd_start[] = { 0x00, 0x10, 0x03, 0x00, 0xAC };

/* ==================== Timing ==================== */
#define LFCLK_HZ                  32768U
#define SECONDS_TO_TICKS(s)       ((uint32_t)(s) * LFCLK_HZ)
#define MS_TO_TICKS(ms)           ((uint32_t)(((uint64_t)(ms) * LFCLK_HZ) / 1000U))

#define SLEEP_PHASE_TICKS         SECONDS_TO_TICKS(5)
#define OPERATE_PHASE_TICKS       SECONDS_TO_TICKS(5)
#define SPS30_BOOT_DELAY_TICKS    MS_TO_TICKS(100)  /* SPS30 cold-boot 안정 대기 (datasheet ~수십 ms, 여유) */

/* ==================== One-time low-power setup ==================== */

/* NFC 핀(P0.09/P0.10)을 GPIO로 전환. UICR.NFCPINS가 PROTECT 상태면 1회 NVMC 기록 후 리셋. */
static void nfc_pins_as_gpio(void)
{
    if ((NRF_UICR->NFCPINS & UICR_NFCPINS_PROTECT_Msk) ==
        (UICR_NFCPINS_PROTECT_NFC << UICR_NFCPINS_PROTECT_Pos))
    {
        NRF_NVMC->CONFIG = NVMC_CONFIG_WEN_Wen;
        while (NRF_NVMC->READY == NVMC_READY_READY_Busy) { }
        NRF_UICR->NFCPINS &= ~UICR_NFCPINS_PROTECT_Msk;
        while (NRF_NVMC->READY == NVMC_READY_READY_Busy) { }
        NRF_NVMC->CONFIG = NVMC_CONFIG_WEN_Ren;
        while (NRF_NVMC->READY == NVMC_READY_READY_Busy) { }
        NVIC_SystemReset();
    }
}

/* I2C/PWR 외 모든 P0 핀 → input + disconnect + pulldown.
 * 사용 핀(P0.05/06/08)은 별도 함수에서 구성하므로 건너뜀. */
static void gpio_all_to_low_power(void)
{
    const uint32_t low_power_cfg =
        (GPIO_PIN_CNF_DIR_Input        << GPIO_PIN_CNF_DIR_Pos)   |
        (GPIO_PIN_CNF_INPUT_Disconnect << GPIO_PIN_CNF_INPUT_Pos) |
        (GPIO_PIN_CNF_PULL_Pulldown    << GPIO_PIN_CNF_PULL_Pos)  |
        (GPIO_PIN_CNF_DRIVE_S0S1       << GPIO_PIN_CNF_DRIVE_Pos) |
        (GPIO_PIN_CNF_SENSE_Disabled   << GPIO_PIN_CNF_SENSE_Pos);

    for (uint32_t pin = 0; pin < 32; pin++)
    {
        if (pin == I2C_SDA_PIN || pin == I2C_SCL_PIN || pin == SPS30_PWR_PIN) continue;
        NRF_P0->PIN_CNF[pin] = low_power_cfg;
    }
}

/* SPS30 PWR 핀: 출력, 초기 LOW (sensor unpowered). */
static void sps30_pwr_pin_init(void)
{
    NRF_P0->OUTCLR = (1UL << SPS30_PWR_PIN);
    NRF_P0->PIN_CNF[SPS30_PWR_PIN] =
        (GPIO_PIN_CNF_DIR_Output       << GPIO_PIN_CNF_DIR_Pos)   |
        (GPIO_PIN_CNF_INPUT_Disconnect << GPIO_PIN_CNF_INPUT_Pos) |
        (GPIO_PIN_CNF_PULL_Disabled    << GPIO_PIN_CNF_PULL_Pos)  |
        (GPIO_PIN_CNF_DRIVE_S0S1       << GPIO_PIN_CNF_DRIVE_Pos) |
        (GPIO_PIN_CNF_SENSE_Disabled   << GPIO_PIN_CNF_SENSE_Pos);
}

static inline void sps30_pwr_on(void)  { NRF_P0->OUTSET = (1UL << SPS30_PWR_PIN); }
static inline void sps30_pwr_off(void) { NRF_P0->OUTCLR = (1UL << SPS30_PWR_PIN); }

/* SPS30 OFF 시 SDA/SCL: 출력 LOW로 강제.
 * 이유: SPS30 전원이 끊기면 외부 풀업이 죽는다. 핀이 부동이면 입력 버퍼 누설(수십~수백 nA)
 *       또는 SPS30 ESD 다이오드를 통한 역방향 누설 발생.
 *       LOW로 능동 구동하면 외부 전류 경로가 모두 닫혀 가장 낮은 전류. */
static void i2c_pins_to_low_power(void)
{
    NRF_P0->OUTCLR = (1UL << I2C_SCL_PIN) | (1UL << I2C_SDA_PIN);
    const uint32_t cfg =
        (GPIO_PIN_CNF_DIR_Output       << GPIO_PIN_CNF_DIR_Pos)   |
        (GPIO_PIN_CNF_INPUT_Disconnect << GPIO_PIN_CNF_INPUT_Pos) |
        (GPIO_PIN_CNF_PULL_Disabled    << GPIO_PIN_CNF_PULL_Pos)  |
        (GPIO_PIN_CNF_DRIVE_S0S1       << GPIO_PIN_CNF_DRIVE_Pos) |
        (GPIO_PIN_CNF_SENSE_Disabled   << GPIO_PIN_CNF_SENSE_Pos);
    NRF_P0->PIN_CNF[I2C_SCL_PIN] = cfg;
    NRF_P0->PIN_CNF[I2C_SDA_PIN] = cfg;
}

/* 활성 가능 peripheral 강제 종료 (디버거 attach 잔여 등 방어). */
static void peripherals_off(void)
{
    NRF_UART0->ENABLE  = UART_ENABLE_ENABLE_Disabled;
    NRF_UARTE0->ENABLE = UARTE_ENABLE_ENABLE_Disabled;
    NRF_TWIM0->ENABLE  = TWIM_ENABLE_ENABLE_Disabled;
    NRF_TWIM1->ENABLE  = TWIM_ENABLE_ENABLE_Disabled;
    NRF_TWIS0->ENABLE  = TWIS_ENABLE_ENABLE_Disabled;
    NRF_TWIS1->ENABLE  = TWIS_ENABLE_ENABLE_Disabled;
    NRF_SPIM0->ENABLE  = SPIM_ENABLE_ENABLE_Disabled;
    NRF_SPIM1->ENABLE  = SPIM_ENABLE_ENABLE_Disabled;
    NRF_SPIM2->ENABLE  = SPIM_ENABLE_ENABLE_Disabled;
    NRF_SPIS0->ENABLE  = SPIS_ENABLE_ENABLE_Disabled;
    NRF_SPIS1->ENABLE  = SPIS_ENABLE_ENABLE_Disabled;
    NRF_SPIS2->ENABLE  = SPIS_ENABLE_ENABLE_Disabled;
    NRF_TIMER0->TASKS_SHUTDOWN = 1;
    NRF_TIMER1->TASKS_SHUTDOWN = 1;
    NRF_TIMER2->TASKS_SHUTDOWN = 1;
    NRF_TIMER3->TASKS_SHUTDOWN = 1;
    NRF_TIMER4->TASKS_SHUTDOWN = 1;
    NRF_SAADC->ENABLE  = SAADC_ENABLE_ENABLE_Disabled;
    NRF_COMP->ENABLE   = COMP_ENABLE_ENABLE_Disabled;
    NRF_LPCOMP->ENABLE = LPCOMP_ENABLE_ENABLE_Disabled;
    NRF_PWM0->ENABLE   = PWM_ENABLE_ENABLE_Disabled;
    NRF_PWM1->ENABLE   = PWM_ENABLE_ENABLE_Disabled;
    NRF_PWM2->ENABLE   = PWM_ENABLE_ENABLE_Disabled;
    NRF_PDM->ENABLE    = PDM_ENABLE_ENABLE_Disabled;
    NRF_I2S->ENABLE    = I2S_ENABLE_ENABLE_Disabled;
    NRF_RADIO->TASKS_DISABLE = 1;
    NRF_NFCT->TASKS_DISABLE  = 1;
    NRF_CLOCK->TASKS_HFCLKSTOP = 1;
}

/* DC/DC 컨버터 ON. PCA10040/LCN-100 모두 외부 인덕터 장착 가정.
 * LDO 대비 슬립 전류 ~30~40% 감소. */
static void dcdc_enable(void)
{
    NRF_POWER->DCDCEN = POWER_DCDCEN_DCDCEN_Enabled;
}

/* ==================== Sleep timer (LFCLK + RTC0) ==================== */

/* LFRC(internal RC) 사용. 추가 ~0.7 µA, 정확도 ±5%.
 * 외부 32.768 kHz 결정자가 있다면 SRC를 Xtal로 바꿔도 좋음 (정확도↑, 추가 전류 거의 동일). */
static void lfclk_rtc_init(void)
{
    NRF_CLOCK->LFCLKSRC = (CLOCK_LFCLKSRC_SRC_RC << CLOCK_LFCLKSRC_SRC_Pos);
    NRF_CLOCK->EVENTS_LFCLKSTARTED = 0;
    NRF_CLOCK->TASKS_LFCLKSTART = 1;
    while (NRF_CLOCK->EVENTS_LFCLKSTARTED == 0) { }

    NRF_RTC0->PRESCALER = 0;                          /* 30.5 µs/tick */
    NRF_RTC0->INTENSET  = RTC_INTENSET_COMPARE0_Msk;  /* event → NVIC pending */
}

/* SEVONPEND: NVIC pending bit이 set되면 CPU에 EVENT 신호 → __WFE wake.
 * IRQ 핸들러 정의 불필요하도록 PRIMASK=1로 globally mask. */
static void cpu_sleep_init(void)
{
    SCB->SCR |= SCB_SCR_SEVONPEND_Msk;
    __disable_irq();
}

/* RTC0 COMPARE0 만료까지 WFE 슬립. 슬립 동안 HFCLK는 자동 정지. */
static void sleep_ticks(uint32_t ticks)
{
    NRF_RTC0->TASKS_STOP  = 1;
    NRF_RTC0->TASKS_CLEAR = 1;
    NRF_RTC0->EVENTS_COMPARE[0] = 0;
    NVIC_ClearPendingIRQ(RTC0_IRQn);

    NRF_RTC0->CC[0] = ticks;
    NRF_RTC0->TASKS_START = 1;

    while (NRF_RTC0->EVENTS_COMPARE[0] == 0)
    {
        __WFE();
    }

    NRF_RTC0->EVENTS_COMPARE[0] = 0;
    NVIC_ClearPendingIRQ(RTC0_IRQn);
    NRF_RTC0->TASKS_STOP = 1;
}

/* ==================== TWIM (I2C master) ==================== */

static void twi_enable(void)
{
    /* LCN-100 보드에는 외부 I2C 풀업 저항이 없음 → nRF52 내부 풀업 필수.
     * 내부 풀업 ≈ 13 kΩ. 100 kHz I2C 짧은 보드 트레이스에서 SPS30 동작 충분.
     * SCL/SDA = input(read SDA) + S0D1(open-drain output, low만 구동) + 내부 풀업. */
    const uint32_t cfg =
        (GPIO_PIN_CNF_DIR_Input      << GPIO_PIN_CNF_DIR_Pos)   |
        (GPIO_PIN_CNF_INPUT_Connect  << GPIO_PIN_CNF_INPUT_Pos) |
        (GPIO_PIN_CNF_PULL_Pullup    << GPIO_PIN_CNF_PULL_Pos)  |
        (GPIO_PIN_CNF_DRIVE_S0D1     << GPIO_PIN_CNF_DRIVE_Pos) |
        (GPIO_PIN_CNF_SENSE_Disabled << GPIO_PIN_CNF_SENSE_Pos);
    NRF_P0->PIN_CNF[I2C_SCL_PIN] = cfg;
    NRF_P0->PIN_CNF[I2C_SDA_PIN] = cfg;

    NRF_TWIM0->PSEL.SCL  = I2C_SCL_PIN;
    NRF_TWIM0->PSEL.SDA  = I2C_SDA_PIN;
    NRF_TWIM0->FREQUENCY = TWIM_FREQUENCY_FREQUENCY_K100;
    NRF_TWIM0->ADDRESS   = SPS30_I2C_ADDR;
    NRF_TWIM0->ENABLE    = TWIM_ENABLE_ENABLE_Enabled;
}

static void twi_disable(void)
{
    NRF_TWIM0->ENABLE   = TWIM_ENABLE_ENABLE_Disabled;
    NRF_TWIM0->PSEL.SCL = 0xFFFFFFFFUL;
    NRF_TWIM0->PSEL.SDA = 0xFFFFFFFFUL;
}

/* Blocking write. 폴링 + 대략 50 ms guard timeout @ 64 MHz.
 * 에러 시 TASKS_STOP을 발행해 bus 잠금을 해제. */
static bool twi_write(uint8_t *data, uint8_t len)
{
    NRF_TWIM0->TXD.PTR    = (uint32_t)data;     /* RAM 주소여야 함 (EasyDMA 제약) */
    NRF_TWIM0->TXD.MAXCNT = len;
    NRF_TWIM0->EVENTS_STOPPED = 0;
    NRF_TWIM0->EVENTS_ERROR   = 0;
    NRF_TWIM0->SHORTS = TWIM_SHORTS_LASTTX_STOP_Msk;
    NRF_TWIM0->TASKS_STARTTX = 1;

    uint32_t guard = 6000000U;
    while (!NRF_TWIM0->EVENTS_STOPPED && !NRF_TWIM0->EVENTS_ERROR && --guard) { }

    /* 에러 후엔 STOPPED가 안 뜰 수 있으므로 명시적 STOP 후 대기 */
    if (NRF_TWIM0->EVENTS_ERROR && !NRF_TWIM0->EVENTS_STOPPED)
    {
        NRF_TWIM0->TASKS_STOP = 1;
        guard = 600000U;
        while (!NRF_TWIM0->EVENTS_STOPPED && --guard) { }
    }

    bool ok = (NRF_TWIM0->EVENTS_STOPPED != 0) && (NRF_TWIM0->EVENTS_ERROR == 0);
    NRF_TWIM0->EVENTS_STOPPED = 0;
    NRF_TWIM0->EVENTS_ERROR   = 0;
    return ok;
}

/* ==================== main ==================== */

int main(void)
{
    /* One-time low-power init */
    nfc_pins_as_gpio();
    gpio_all_to_low_power();
    sps30_pwr_pin_init();      /* PWR=LOW */
    i2c_pins_to_low_power();   /* SDA/SCL=LOW (sensor unpowered) */
    peripherals_off();
    dcdc_enable();
    lfclk_rtc_init();
    cpu_sleep_init();

    while (true)
    {
        /* ---------- Sleep phase: 5 s ---------- */
        /* SPS30 OFF, TWIM OFF, all pins quiet. MCU System ON sleep. */
        sleep_ticks(SLEEP_PHASE_TICKS);

        /* ---------- Operate phase: 5 s ---------- */
        sps30_pwr_on();                              /* SPS30 부팅 시작 */
        twi_enable();                                /* SDA/SCL → 풀업+open-drain */
        sleep_ticks(SPS30_BOOT_DELAY_TICKS);         /* ~50 ms 부팅 대기 */
        (void)twi_write(sps30_cmd_start,
                        sizeof(sps30_cmd_start));    /* Start Measurement (float mode) */
        /* 남은 동작 시간: SPS30이 자체적으로 측정/팬 구동, MCU는 슬립 */
        sleep_ticks(OPERATE_PHASE_TICKS - SPS30_BOOT_DELAY_TICKS);

        /* 동작 종료: 전원 차단 → I2C 라인 LOW로 복귀 (다음 슬립 준비) */
        twi_disable();
        sps30_pwr_off();
        i2c_pins_to_low_power();
    }
}
