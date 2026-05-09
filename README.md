# nRF52832 + SPS30 Low-Power Cycle Test

> 5초 슬립 → 5초 동작(SPS30 Start Measurement) 사이클을 반복하며 Monsoon Power Monitor로 전류 프로파일을 측정하기 위한 최소 펌웨어.

**English summary:** Bare-metal firmware for nRF52832 (no SoftDevice, no SDK libraries) that wakes the Sensirion SPS30 PM sensor every 10 seconds (5 s sleep / 5 s operate) for power-profiling. Demonstrates RTC-based sleep, TWIM (I2C) usage with EasyDMA, GPIO low-leakage configuration, and DC/DC enablement on the nRF52832.

---

## 특징

- **SoftDevice·SDK 라이브러리 의존성 없음** — `nrf.h`(CMSIS) + startup 파일만 사용
- **System ON sleep + RTC0 웨이크** — LFRC + `__WFE` + `SEVONPEND` 패턴, 슬립 중 IRQ 핸들러 불필요
- **µA 단위 슬립 전류** — 모든 GPIO disconnect, 모든 peripheral disable, NFC 핀 GPIO 전환, DC/DC ON
- **TWIM(I2C) raw 레지스터 구동** — SDK 드라이버 없이 SPS30 Start Measurement 명령 전송
- **외부 풀업 불필요** — nRF52 내부 풀업(13 kΩ) 사용

## 하드웨어

| 항목 | 값 |
|---|---|
| MCU | Nordic nRF52832 (QFN48, xxAA) |
| 보드 | LCN-100 (커스텀, PCA10040 기반 호환) |
| 센서 | Sensirion SPS30 (PM2.5/10 광학 센서) |
| 디버거 | Segger J-Link |
| 전원 측정 | Monsoon High-Voltage Power Monitor |

### 핀맵 (LCN-100)

| 신호 | nRF52 핀 | 비고 |
|---|---|---|
| I2C SDA | P0.05 | 내부 풀업 사용 |
| I2C SCL | P0.06 | 내부 풀업 사용 |
| SPS30 PWR | P0.08 | Active High (전원 게이트) |

## 빌드

### 환경

- **IDE**: Segger Embedded Studio (SES) v5.x 이상
- **SDK**: nRF5 SDK v16.x / v17.x — `modules/nrfx/mdk` 의 startup·CMSIS만 사용
- **툴체인**: SES 내장 GCC ARM

### 절차

1. 저장소 clone

   ```sh
   git clone <this-repo>.git
   cd lowpower_test/blinky
   ```

2. `pca10040/blank/ses/blinky_pca10040.emProject` 의 include path 수정

   기본값은 `../../../../../DeviceDownload/nRF5SDK160098a08e2/...` 입니다. 본인의 nRF5 SDK 경로에 맞춰 변경하세요. 필요한 SDK 파일은 다음 셋뿐입니다:

   - `modules/nrfx/mdk/system_nrf52.c`
   - `modules/nrfx/mdk/ses_startup_nrf52.s`
   - `modules/nrfx/mdk/ses_startup_nrf_common.s`

3. SES에서 `Build → Build blinky_pca10040`

4. `Target → Download blinky_pca10040`

## 동작 원리

```
                ┌─── 5 s ───┐  ┌──────── 5 s ────────┐
   Sleep ───────┤  SPS30 OFF ├─┤ SPS30 ON + Measure  ├─── repeat
                │  ~2 µA     │ │  8 mA → 60 mA(fan)  │
                └────────────┘ └─────────────────────┘
```

### Sleep phase (5 s)

- SPS30 PWR=LOW
- TWIM disable, SDA/SCL을 출력 LOW로 강제 (외부 풀업 없는 보드에서 누설 차단)
- 모든 peripheral OFF, HFCLK OFF
- LFRC + RTC0 COMPARE0가 5 s 후 wake 신호 → `__WFE` 해제

### Operate phase (5 s)

- SPS30 PWR=HIGH (전원 인가)
- TWIM 활성화 (SDA/SCL 내부 풀업 + open-drain S0D1)
- 100 ms 부팅 대기
- Start Measurement 명령 (`{0x00,0x10,0x03,0x00,0xAC}` — float mode + Sensirion CRC-8) 전송
- 남은 ~4.9 s 동안 MCU는 다시 슬립, SPS30이 자체적으로 측정/팬 구동
- 사이클 종료: TWIM disable → SPS30 PWR=LOW → SDA/SCL output LOW 복귀

## 예상 전류 (VDD = 3.0 V, 25 °C)

| 구간 | 예상 전류 | 비고 |
|---|---|---|
| Sleep 5 s | **2 ~ 3 µA** | nRF52 System ON sleep + LFRC + RTC, SPS30 차단 |
| Operate 5 s | **8 → 60 mA** | SPS30 idle(~8 mA) → 팬 가속(~60 mA, 안정까지 ~8 s) |
| 전원 인가 순간 | 짧은 inrush | SPS30 입력 캡 충전, ~10 ms |

```
Current
 60 mA |        ╱─────╲              ╱─────╲
 20 mA |       ╱       ╲            ╱       ╲
  8 mA |      ┃         ┃          ┃         ┃    ← SPS30 fan ramp
 100µA |______┛         ┗__________┛         ┗____
   2µA |▁▁▁▁▁▁           ▁▁▁▁▁▁▁▁▁▁           ▁▁▁  ← MCU sleep + RTC
       └────────┴────────┴─────────┴────────┴────► time(s)
        0       5        10        15       20
```

## 구현 노트 — 흔한 함정

### TWIM EasyDMA는 flash 주소 못 읽음

```c
static const uint8_t cmd[] = { ... };  // ❌ flash(.rodata) → EasyDMA fail
static       uint8_t cmd[] = { ... };  // ✅ RAM(.data)
```

`const`를 붙이면 명령 버퍼가 flash에 위치해 TWIM이 ERROR 이벤트만 띄우고 실제 I2C 전송이 일어나지 않습니다. nRF52 시리즈 공통 함정.

### NFC 핀(P0.09/P0.10)

부팅 시 UICR `NFCPINS=PROTECT` 상태이면 1회 NVMC 기록으로 `Disabled`(GPIO 모드)로 전환 후 `NVIC_SystemReset()`. 이후 재부팅에선 skip. `CONFIG_NFCT_PINS_AS_GPIOS` 매크로 없이 main.c 단독으로 처리됩니다.

### `__WFE` 기상에 IRQ 핸들러 없음

`SCB->SCR.SEVONPEND` 활성 + `__disable_irq()`(PRIMASK=1) 조합으로 NVIC pending bit set만으로 WFE가 깨도록 함. 따라서 RTC0_IRQHandler 정의 불필요. 깨어난 후 `EVENTS_COMPARE` 와 `NVIC_ClearPendingIRQ`로 직접 정리.

### Sleep 중 I2C 라인은 출력 LOW

외부 풀업이 SPS30 PWR 도메인에서만 공급되므로 SPS30 OFF 시 풀업이 죽습니다. 이때 핀을 floating input으로 두면 입력 버퍼 누설(수십~수백 nA)이 발생. **출력 LOW로 능동 구동**해 누설 경로를 닫습니다.

### DC/DC 인덕터

PCA10040/LCN-100 기준 외부 인덕터(L1, DCC/DEC4) 장착 가정. 미장착 보드에서 `dcdc_enable()` 호출 시 무해하나 LDO만 동작 → 전류 절감 효과 없음.

## Monsoon 측정 시 주의

1. **J-Link 분리 필수** — SWD 핀 누설로 수십 µA 추가
2. **VDD = 3.0 V 권장** — 데이터시트 sleep 전류 기준 동일 조건
3. **Sample rate ≥ 5 ksps** — 5 s 사이클의 transition을 충분히 캡처
4. **첫 부팅 한정 추가 spike** — UICR.NFCPINS 1회 갱신 + reset로 부팅 직후에만 발생, 이후 사이클부터는 일정

## 디렉토리 구조

```
blinky/
├── main.c                                 # 본 펌웨어 본체
├── README.md                              # 본 문서
├── CLAUDE.md                              # AI 보조 작업용 가이드
├── blinky.eww                             # SES workspace
└── pca10040/blank/ses/
    ├── blinky_pca10040.emProject          # SES 프로젝트
    └── flash_placement.xml                # 메모리 배치
```

## License

원본 Nordic blinky 예제(BSD 3-Clause, Nordic Semiconductor) 위에 작성됨. 본 저장소의 추가 코드는 동일 BSD 3-Clause로 배포합니다.

## Reference

- [Nordic nRF52832 Product Specification](https://infocenter.nordicsemi.com/topic/ps_nrf52832/nrf52832_ps.html)
- [Sensirion SPS30 Datasheet](https://sensirion.com/products/catalog/SPS30/)
- [nRF5 SDK Documentation](https://infocenter.nordicsemi.com/topic/sdk_nrf5_v17.1.0/index.html)
- [Monsoon High Voltage Power Monitor](https://www.msoon.com/high-voltage-power-monitor)
