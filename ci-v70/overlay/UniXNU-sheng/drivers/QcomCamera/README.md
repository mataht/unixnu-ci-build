# QcomCamera

Freestanding C11 core and XNU/IOKit kernel bridge for the Qualcomm SM8550 (Kailua) Titan 780 Camera Subsystem (CAMSS), targeting the Xiaomi Pad 6S Pro (`sheng`).

## Supported Sensors

| Role | Sensor | Bus | PHY / Pipeline | Mode | Bayer | Chip ID |
| --- | --- | --- | --- | --- | --- | --- |
| Rear Main (50 MP) | Samsung S5KJN1 | CCI0 M1 `@ 0x10` | CSIPHY3 (4-lane) → CSID_LITE0 → VFE_LITE0 | 4080×2296 RAW10 | GRBG | `0x38E1` `@ 0x0000` |
| Front (32 MP) | OmniVision OV32D40 | CCI1 M1 `@ 0x10` | CSIPHY4 (4-lane) → CSID_LITE1 → VFE_LITE1 | 3264×1836 RAW10 | BGGR | `0x563244` `@ 0x300A` |
| Rear Depth (2 MP, probe) | OmniVision OV02B1B | CCI1 M0 `@ 0x3C` | CSIPHY1 (1-lane) | 1600×1200 RAW10 | BGGR | `0x002B` `@ 0x0002` |

## Hardware Alignment

Register maps, clocks, power domains, interrupts, and SMMU stream IDs align with upstream Linux (`torvalds/linux`):

- `arch/arm64/boot/dts/qcom/sm8550.dtsi` (bases, sizes, GIC SPIs, `apps_smmu` SID `0x800` / mask `0x20`)
- `drivers/clk/qcom/gcc-sm8550.c` & `camcc-sm8550.c` (Lucid OLE PLL0, Rivian EVO PLL2, `TITAN_TOP_GDSCR` `0x14058`, `CSI3PHYTIMER` on `PLL0_OUT_EVEN` / 1.5, `CSI4PHYTIMER` on `PLL0_OUT_ODD` / 1)
- `drivers/i2c/busses/i2c-qcom-cci.c` (CCI v2 opcodes & IRQ handling)
- `drivers/media/platform/qcom/camss/camss-csiphy-3ph-1-0.c` (100-entry SM8550 lane sequence & settle timer)
- `drivers/media/platform/qcom/camss/camss-csid-gen3.c` & `camss-vfe-gen3.c` (Titan 780 RDI0/WM0 40-bit `pa >> 8` addressing)
- TLMM `egpio_enable` (bit 12) claimed automatically when `egpio_present` (bit 11) is set (GPIO 104 `MCLK4`, GPIO 208/209 `CCI1_1`)
- Safe idle power-down only asserts `RESET_N` LOW and gates `MCLK2`/`MCLK4`

## Layout

- `include/` — Public C11 headers (`QcomCamHw`, `QcomCamCci`, `QcomCamCsiphy`, `QcomCamCsid`, `QcomCamVfe`, `QcomCamSensor`, `QcomCamIsp`, `QcomCamPipeline`)
- `src/` — Freestanding C11 implementation (large tables in `__DATA,__firmware` on macOS XNU, 0 B in `__TEXT,__const`)
- `kernel/` — XNU/IOKit bridge (`QcomCameraDarwin.h/.cpp`) with 16 KiB-aligned 40-bit DMA, `AppsSmmuLock`, and `armcpu_spi_attach` weak hooks
- `tests/` — Host unit tests covering every module plus the Darwin bridge under ASan+UBSan
- `tools/` — `check.sh` build/test/section-size gate and `verify-mainline.py` register checker

## Verification

```bash
./tools/check.sh
```

## License

`BSD-2-Clause-Patent`
