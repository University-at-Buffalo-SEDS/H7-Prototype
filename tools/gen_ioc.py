#!/usr/bin/env python3
"""Generate H7-Prototype.ioc from the schematic pin map (H7 Prototype FK.pdf, Compute sheet)."""
import sys

out = sys.argv[1]
K = {}          # key -> value
pins = []       # Mcu.PinN order
ips = []        # Mcu.IPN order


def kv(k, v):
    K[k] = v


def ipparams(ip, d, without_check=None):
    for k, v in d.items():
        kv(f"{ip}.{k}", v)
    kv(f"{ip}.IPParameters", ",".join(d.keys()))
    if without_check:
        kv(f"{ip}.IPParametersWithoutCheck", ",".join(without_check))


def pin(name, signal, mode=None, label=None, gpio=None, locked=True):
    pins.append(name)
    kv(f"{name}.Signal", signal)
    if mode:
        kv(f"{name}.Mode", mode)
    params = []
    if label:
        kv(f"{name}.GPIO_Label", label)
        params.append("GPIO_Label")
    if gpio:
        for k, v in gpio.items():
            kv(f"{name}.{k}", v)
            params.append(k)
    if params:
        kv(f"{name}.GPIOParameters", ",".join(params))
    if locked:
        kv(f"{name}.Locked", "true")


def vpin(name, signal, mode):
    pins.append(name)
    kv(f"{name}.Signal", signal)
    kv(f"{name}.Mode", mode)


# ---------------------------------------------------------------- project / MCU
kv("CAD.formats", "")
kv("CAD.pinconfig", "")
kv("CAD.provider", "")
kv("File.Version", "6")
kv("GPIO.groupedBy", "Group By Peripherals")
kv("KeepUserPlacement", "false")
kv("MMTAppRegionsCount", "0")
kv("MMTConfigApplied", "false")
kv("MMTSectionSuffix", "")
kv("Mcu.CPN", "STM32H735IGK6")
kv("Mcu.Family", "STM32H7")
kv("Mcu.Name", "STM32H735IGKx")
kv("Mcu.Package", "UFBGA176")
kv("Mcu.ThirdPartyNb", "0")
kv("Mcu.UserConstants", "")
kv("Mcu.UserName", "STM32H735IGKx")
kv("MxCube.Version", "6.19.0")
kv("MxDb.Version", "DB.6.0.190")
kv("PinOutPanel.CurrentBGAView", "Top")
kv("PinOutPanel.RotationAngle", "0")
kv("board", "custom")

pm = {
    "AskForMigrate": "true", "BackupPrevious": "false", "CompilerLinker": "GCC",
    "CompilerOptimize": "6", "ComputerToolchain": "false", "CoupleFile": "true",
    "CustomerFirmwarePackage": "", "DefaultFWLocation": "true", "DeletePrevious": "true",
    "DeviceId": "STM32H735IGKx", "FirmwarePackage": "STM32Cube FW_H7 V1.13.0",
    "FreePins": "false", "FreePinsContext": "", "HalAssertFull": "false",
    "HeapSize": "0x1000", "KeepUserCode": "true", "LastFirmware": "true",
    "LibraryCopy": "1", "MainLocation": "Core/Src", "MultiThreaded": "true",
    "NoMain": "false", "PreviousToolchain": "", "ProjectBuild": "false",
    "ProjectFileName": "H7-Prototype.ioc", "ProjectName": "H7-Prototype",
    "ProjectStructure": "", "RegisterCallBack": "", "StackSize": "0x1000",
    "TargetToolchain": "CMake", "ThreadSafeStrategy": "Cortex-M7NS\\:Default,",
    "ToolChainLocation": "", "UAScriptAfterPath": "", "UAScriptBeforePath": "",
    "UnderRoot": "false",
}
for k, v in pm.items():
    kv(f"ProjectManager.{k}", v)
# OCTOSPI1/2 are owned by the bootloader (the app executes from them); SD init is deferred to FileX.
kv("ProjectManager.functionlistsort", "1-SystemClock_Config-RCC-false-HAL-false,2-MX_GPIO_Init-GPIO-false-HAL-true,3-MX_DMA_Init-DMA-false-HAL-true,4-MX_ADC1_Init-ADC1-false-HAL-true,5-MX_CRC_Init-CRC-false-HAL-true,6-MX_CRYP_Init-CRYP-false-HAL-true,7-MX_DAC1_Init-DAC1-false-HAL-true,8-MX_FDCAN1_Init-FDCAN1-false-HAL-true,9-MX_HASH_Init-HASH-false-HAL-true,10-MX_OCTOSPI1_Init-OCTOSPI1-true-HAL-true,11-MX_OCTOSPI2_Init-OCTOSPI2-true-HAL-true,12-MX_RNG_Init-RNG-false-HAL-true,13-MX_RTC_Init-RTC-false-HAL-true,14-MX_SDMMC1_SD_Init-SDMMC1-true-HAL-true,15-MX_TIM6_Init-TIM6-false-HAL-true,16-MX_UART4_Init-UART4-false-HAL-true,17-MX_USART2_UART_Init-USART2-false-HAL-true,18-MX_USB_OTG_HS_PCD_Init-USB_OTG_HS-false-HAL-true,19-MX_TIM2_Init-TIM2-false-HAL-true,"
    "20-MX_TIM4_Init-TIM4-false-HAL-true,21-MX_IWDG1_Init-IWDG1-true-HAL-true,22-MX_DTS_Init-DTS-false-HAL-true,"
    "0-MX_CORTEX_M7_Init-CORTEX_M7-false-HAL-true")

# ---------------------------------------------------------------- CORTEX / MPU
# Region0 (background): 4 GB no-access with sub-regions 0,1,2,7 disabled, i.e. it
# blocks 0x60000000-0xDFFFFFFF so the M7 cannot speculatively touch OCTOSPI space.
# Region1: OCTOSPI2 HyperRAM  @0x70000000 (64 MB) normal, cacheable.
# Region2: OCTOSPI1 HyperFlash@0x90000000 (64 MB) normal, cacheable.
R1 = "S-Cortex_Memory_Protection_Unit_Region1_Settings_S"
R2 = "S-Cortex_Memory_Protection_Unit_Region2_Settings_S"
R3 = "S-Cortex_Memory_Protection_Unit_Region3_Settings_S"
cortex = {
    "default_mode_Activation": "1",
    "CPU_ICache": "Enabled",
    "CPU_DCache": "Enabled",
    "MPU_Control": "MPU_HFNMI_PRIVDEF",
    "BaseAddress_Spec": "0x0",
    "Size_Spec": "MPU_REGION_SIZE_4GB",
    "SubRegionDisable_Spec": "0x87",
    "TypeExtField_Spec": "MPU_TEX_LEVEL0",
    "AccessPermission_Spec": "MPU_REGION_NO_ACCESS",
    "DisableExec_Spec": "MPU_INSTRUCTION_ACCESS_DISABLE",
    "IsShareable_Spec": "MPU_ACCESS_SHAREABLE",
    f"Enable_{R1}": "MPU_REGION_ENABLE",
    f"BaseAddress_{R1}": "0x70000000",
    f"Size_{R1}": "MPU_REGION_SIZE_64MB",
    f"TypeExtField_{R1}": "MPU_TEX_LEVEL1",
    f"AccessPermission_{R1}": "MPU_REGION_FULL_ACCESS",
    f"IsCacheable_{R1}": "MPU_ACCESS_CACHEABLE",
    f"IsBufferable_{R1}": "MPU_ACCESS_BUFFERABLE",
    f"Enable_{R2}": "MPU_REGION_ENABLE",
    f"BaseAddress_{R2}": "0x90000000",
    f"Size_{R2}": "MPU_REGION_SIZE_64MB",
    f"TypeExtField_{R2}": "MPU_TEX_LEVEL1",
    f"AccessPermission_{R2}": "MPU_REGION_FULL_ACCESS",
    f"IsCacheable_{R2}": "MPU_ACCESS_CACHEABLE",
    f"IsBufferable_{R2}": "MPU_ACCESS_BUFFERABLE",
    # Region3: SRAM2 (D2) 32 KB, normal non-cacheable -> DMA buffers (.dma_buffer)
    f"Enable_{R3}": "MPU_REGION_ENABLE",
    f"BaseAddress_{R3}": "0x30000000",
    f"Size_{R3}": "MPU_REGION_SIZE_32KB",
    f"TypeExtField_{R3}": "MPU_TEX_LEVEL1",
    f"AccessPermission_{R3}": "MPU_REGION_FULL_ACCESS",
    f"IsCacheable_{R3}": "MPU_ACCESS_NOT_CACHEABLE",
    f"IsBufferable_{R3}": "MPU_ACCESS_NOT_BUFFERABLE",
    f"DisableExec_{R3}": "MPU_INSTRUCTION_ACCESS_DISABLE",
}
ipparams("CORTEX_M7", cortex)

# ---------------------------------------------------------------- SYS / debug / timebase
kv("SYS.userName", "SYS")
pin("PA13(JTMS/SWDIO)", "DEBUG_JTMS-SWDIO", "Serial_Wire", label="DEBUG_SWDIO")
pin("PA14(JTCK/SWCLK)", "DEBUG_JTCK-SWCLK", "Serial_Wire", label="DEBUG_SWCLK")
vpin("VP_SYS_VS_tim7", "SYS_VS_tim7", "TIM7")

# ---------------------------------------------------------------- RCC / clocks
# Y1: 25 MHz TCXO (ECS-TXO-2520MV) -> PH0 only => HSE bypass.  Y2: 32.768 kHz crystal.
pin("PH0-OSC_IN", "RCC_OSC_IN", "HSE-External-Clock-Source", label="OSC_IN")
pin("PC14-OSC32_IN", "RCC_OSC32_IN", "LSE-External-Oscillator")
pin("PC15-OSC32_OUT", "RCC_OSC32_OUT", "LSE-External-Oscillator")

rcc = {
    "HSE_VALUE": "25000000",
    "SupplySource": "PWR_DIRECT_SMPS_SUPPLY",        # VLXSMPS->L1->VFBSMPS/VCAP/VDDLDO
    "PWR_Regulator_Voltage_Scale": "PWR_REGULATOR_VOLTAGE_SCALE0",
    "PLLSourceVirtual": "RCC_PLLSOURCE_HSE",
    "SYSCLKSource": "RCC_SYSCLKSOURCE_PLLCLK",
    # PLL1: 25/5*104 = 520 MHz VCO -> P=520 (SYSCLK), Q=130, R=260
    "DIVM1": "5", "DIVN1": "104", "DIVP1": "1", "DIVQ1": "4", "DIVR1": "2", "PLLFRACN": "0",
    # PLL2: 25/5*80 = 400 MHz VCO -> P=50 (ADC), Q=200, R=200 (OCTOSPI, SDMMC)
    "DIVM2": "5", "DIVN2": "80", "DIVP2": "8", "DIVQ2": "2", "DIVR2": "2", "PLL2FRACN": "0",
    # PLL3: 25/5*48 = 240 MHz VCO -> Q=48 (USB)
    "DIVM3": "5", "DIVN3": "48", "DIVP3": "2", "DIVQ3": "5", "DIVR3": "2",
    "HPRE": "RCC_HCLK_DIV2",
    "D1PPRE": "RCC_APB3_DIV2",
    "D2PPRE1": "RCC_APB1_DIV2",
    "D2PPRE2": "RCC_APB2_DIV2",
    "D3PPRE": "RCC_APB4_DIV2",
    "QSPICLockSelection": "RCC_OSPICLKSOURCE_D1HCLK",   # 260 MHz
    "SDMMC1CLockSelection": "RCC_SDMMCCLKSOURCE_PLL2",
    "FDCANCLockSelection": "RCC_FDCANCLKSOURCE_HSE",
    "ADCCLockSelection": "RCC_ADCCLKSOURCE_PLL2",
    "USBCLockSelection": "RCC_USBCLKSOURCE_PLL3",
    "RTCClockSelection": "RCC_RTCCLKSOURCE_LSE",
    # ECX-.327-CDX-1293: ESR 70k, CL 12.5 pF -> gm_crit ~2.3 uA/V, needs HIGH drive (2.7 uA/V)
    "LSE_Drive_Capability": "RCC_LSEDRIVE_HIGH",
}
ipparams("RCC", rcc)

# ---------------------------------------------------------------- OCTOSPI1 : HyperFlash S26HL512T (64 MB) on Port1
pin("PB2", "OCTOSPIM_P1_CLK", "O1_P1_CLK", label="FLASH_CK")
pin("PF11", "OCTOSPIM_P1_NCLK", "OCTOSPI1_Port1_NCLK", label="FLASH_CKn")
pin("PE11", "OCTOSPIM_P1_NCS", "OCTOSPI1_Port1_NCS", label="FLASH_CSn")
pin("PC5", "OCTOSPIM_P1_DQS", "OCTOSPI1_Port1_DQS", label="FLASH_DS")
pin("PA2", "OCTOSPIM_P1_IO0", "OCTOSPI1_IOL_Port1L", label="FLASH_DQ0")
pin("PB0", "OCTOSPIM_P1_IO1", "OCTOSPI1_IOL_Port1L", label="FLASH_DQ1")
pin("PA7", "OCTOSPIM_P1_IO2", "OCTOSPI1_IOL_Port1L", label="FLASH_DQ2")
pin("PA6", "OCTOSPIM_P1_IO3", "OCTOSPI1_IOL_Port1L", label="FLASH_DQ3")
pin("PE7", "OCTOSPIM_P1_IO4", "OCTOSPI1_IOH_Port1H", label="FLASH_DQ4")
pin("PH3", "OCTOSPIM_P1_IO5", "OCTOSPI1_IOH_Port1H", label="FLASH_DQ5")
pin("PE9", "OCTOSPIM_P1_IO6", "OCTOSPI1_IOH_Port1H", label="FLASH_DQ6")
pin("PE10", "OCTOSPIM_P1_IO7", "OCTOSPI1_IOH_Port1H", label="FLASH_DQ7")
vpin("VP_OCTOSPI1_VS_hyperbus", "OCTOSPI1_VS_hyperbus", "hyperbus_mode")
ipparams("OCTOSPI1", {
    "MemoryType": "HAL_OSPI_MEMTYPE_HYPERBUS",
    "DeviceSize": "26",
    "FifoThreshold": "4",
    "ChipSelectHighTime": "2",
    "ClockPrescaler": "5",                       # 260 MHz / 5 = 52 MHz bring-up clock
    "SampleShifting": "HAL_OSPI_SAMPLE_SHIFTING_NONE",
    "DelayHoldQuarterCycle": "HAL_OSPI_DHQC_ENABLE",
    "DelayBlockBypass": "HAL_OSPI_DELAY_BLOCK_USED",
    "ChipSelectBoundary": "0",
    "RWRecoveryTime": "3",
    "AccessTime": "16",
    "WriteZeroLatency": "HAL_OSPI_NO_LATENCY_ON_WRITE",
    "LatencyMode": "HAL_OSPI_VARIABLE_LATENCY",
})

# ---------------------------------------------------------------- OCTOSPI2 : HyperRAM IS66WVH64M8DBLL (64 MB) on Port2
pin("PF4", "OCTOSPIM_P2_CLK", "O2_P2_CLK", label="RAM_CK")
pin("PG12", "OCTOSPIM_P2_NCS", "OCTOSPI2_Port2_NCS", label="RAM_CSn")
pin("PG15", "OCTOSPIM_P2_DQS", "OCTOSPI2_Port2_DQS", label="RAM_RWDS")
pin("PF0", "OCTOSPIM_P2_IO0", "OCTOSPI2_IOL_Port2L", label="RAM_DQ0")
pin("PF1", "OCTOSPIM_P2_IO1", "OCTOSPI2_IOL_Port2L", label="RAM_DQ1")
pin("PF2", "OCTOSPIM_P2_IO2", "OCTOSPI2_IOL_Port2L", label="RAM_DQ2")
pin("PF3", "OCTOSPIM_P2_IO3", "OCTOSPI2_IOL_Port2L", label="RAM_DQ3")
pin("PG0", "OCTOSPIM_P2_IO4", "OCTOSPI2_IOH_Port2H", label="RAM_DQ4")
pin("PG1", "OCTOSPIM_P2_IO5", "OCTOSPI2_IOH_Port2H", label="RAM_DQ5")
pin("PG10", "OCTOSPIM_P2_IO6", "OCTOSPI2_IOH_Port2H", label="RAM_DQ6")
pin("PG11", "OCTOSPIM_P2_IO7", "OCTOSPI2_IOH_Port2H", label="RAM_DQ7")
vpin("VP_OCTOSPI2_VS_octo", "OCTOSPI2_VS_octo", "hyperbus_mode")  # CubeMX DB quirk: OCTOSPI2 HyperBus uses VS_octo
ipparams("OCTOSPI2", {
    "MemoryType": "HAL_OSPI_MEMTYPE_HYPERBUS",
    "DeviceSize": "26",
    "FifoThreshold": "4",
    "ChipSelectHighTime": "8",
    "ClockPrescaler": "5",                       # 260 MHz / 5 = 52 MHz bring-up clock
    "SampleShifting": "HAL_OSPI_SAMPLE_SHIFTING_NONE",
    "DelayHoldQuarterCycle": "HAL_OSPI_DHQC_ENABLE",
    "DelayBlockBypass": "HAL_OSPI_DELAY_BLOCK_USED",
    "ChipSelectBoundary": "23",                  # 8 MB pages -> keep CS# low time bounded
    "Refresh": "200",                            # tCSM 4 us @ 50 MHz
    "RWRecoveryTime": "3",
    "AccessTime": "6",
    "WriteZeroLatency": "HAL_OSPI_LATENCY_ON_WRITE",
    "LatencyMode": "HAL_OSPI_FIXED_LATENCY",
})

# ---------------------------------------------------------------- SDMMC1 4-bit (micro-SD, J7)
for p, s in [("PC8", "SDMMC1_D0"), ("PC9", "SDMMC1_D1"), ("PC10", "SDMMC1_D2"),
             ("PC11", "SDMMC1_D3"), ("PC12", "SDMMC1_CK"), ("PD2", "SDMMC1_CMD")]:
    pin(p, s, "SD_4_bits_Wide_bus", label="SD_" + s.split("_")[1])
ipparams("SDMMC1", {"ClockDiv": "4"})              # 200 MHz / (2*4) = 25 MHz
pin("PG2", "GPIO_Input", label="SD_CARD_DET", gpio={"GPIO_PuPd": "GPIO_NOPULL"})

# ---------------------------------------------------------------- FDCAN1 (TCAN332 -> J9)
pin("PB8", "FDCAN1_RX", "FDCAN_Activate", label="FDCAN1_RX")
pin("PB9", "FDCAN1_TX", "FDCAN_Activate", label="FDCAN1_TX")
ipparams("FDCAN1", {
    "FrameFormat": "FDCAN_FRAME_FD_NO_BRS",
    "Mode": "FDCAN_MODE_NORMAL",
    "AutoRetransmission": "ENABLE",
    "TransmitPause": "DISABLE",
    "ProtocolException": "DISABLE",
    # 25 MHz HSE, 1 Mbit/s nominal: 1 + 19 + 5 = 25 tq, 80 % sample point
    "NominalPrescaler": "1", "NominalSyncJumpWidth": "5",
    "NominalTimeSeg1": "19", "NominalTimeSeg2": "5",
    "DataPrescaler": "1", "DataSyncJumpWidth": "5",
    "DataTimeSeg1": "19", "DataTimeSeg2": "5",
    "MessageRAMOffset": "0",
    "StdFiltersNbr": "1", "ExtFiltersNbr": "1",
    "RxFifo0ElmtsNbr": "16", "RxFifo0ElmtSize": "FDCAN_DATA_BYTES_64",
    "RxFifo1ElmtsNbr": "0", "RxBuffersNbr": "0",
    "TxEventsNbr": "0", "TxBuffersNbr": "0",
    "TxFifoQueueElmtsNbr": "16", "TxFifoQueueMode": "FDCAN_TX_FIFO_OPERATION",
    "TxElmtSize": "FDCAN_DATA_BYTES_64",
})

# ---------------------------------------------------------------- UARTs
pin("PA0", "UART4_TX", "Asynchronous", label="UART4_TX")
pin("PA1", "UART4_RX", "Asynchronous", label="UART4_RX")
ipparams("UART4", {"BaudRate": "115200", "VirtualMode-Asynchronous": "VM_ASYNC"})
pin("PD5", "USART2_TX", "Asynchronous", label="USART2_TX")
pin("PD6", "USART2_RX", "Asynchronous", label="USART2_RX")
ipparams("USART2", {"BaudRate": "115200", "VirtualMode-Asynchronous": "VM_ASYNC"})

# ---------------------------------------------------------------- USB OTG HS (internal FS PHY), device CDC
pin("PA11", "USB_OTG_HS_DM", "Device_Only_FS", label="USB_D_N")
pin("PA12", "USB_OTG_HS_DP", "Device_Only_FS", label="USB_D_P")
ipparams("USB_OTG_HS", {"VirtualMode-Device_Only_FS": "Device_Only_FS"})
# ---------------------------------------------------------------- ADC1 (BUFFER1..4 from TLV9154 buffers)
pin("PA0_C", "ADCx_INP0", label="BUFFER1")
pin("PA1_C", "ADCx_INP1", label="BUFFER2")
pin("PC2", "ADCx_INP12", label="BUFFER3")
pin("PC3", "ADCx_INP13", label="BUFFER4")
for n in (0, 1, 12, 13):
    kv(f"SH.ADCx_INP{n}.0", f"ADC1_INP{n},IN{n}-Single-Ended")
    kv(f"SH.ADCx_INP{n}.ConfNb", "1")
adc = {
    "ClockPrescaler": "ADC_CLOCK_ASYNC_DIV2",
    "Resolution": "ADC_RESOLUTION_16B",
    "ScanConvMode": "ADC_SCAN_ENABLE",
    "ContinuousConvMode": "DISABLE",
    "ExternalTrigConv": "ADC_EXTERNALTRIG_T6_TRGO",
    "ExternalTrigConvEdge": "ADC_EXTERNALTRIGCONVEDGE_RISING",
    "ConversionDataManagement": "ADC_CONVERSIONDATA_DMA_CIRCULAR",
    "Overrun": "ADC_OVR_DATA_OVERWRITTEN",
    "NbrOfConversion": "4",
    "NbrOfConversionFlag": "1",
    "master": "1",
}
for i, (n, rank) in enumerate([(0, 1), (1, 2), (12, 3), (13, 4)]):
    tag = f"-{i}\\#ChannelRegularConversion"
    adc[f"Rank{tag}"] = str(rank)
    adc[f"Channel{tag}"] = f"ADC_CHANNEL_{n}"
    adc[f"SamplingTime{tag}"] = "ADC_SAMPLETIME_64CYCLES_5"
    adc[f"OffsetNumber{tag}"] = "ADC_OFFSET_NONE"
    adc[f"OffsetSignedSaturation{tag}"] = "DISABLE"
ipparams("ADC1", adc)
dma = {"Instance": "DMA1_Stream0", "Direction": "DMA_PERIPH_TO_MEMORY",
       "PeriphInc": "DMA_PINC_DISABLE", "MemInc": "DMA_MINC_ENABLE",
       "PeriphDataAlignment": "DMA_PDATAALIGN_HALFWORD", "MemDataAlignment": "DMA_MDATAALIGN_HALFWORD",
       "Mode": "DMA_CIRCULAR", "Priority": "DMA_PRIORITY_HIGH", "FIFOMode": "DMA_FIFOMODE_DISABLE",
       "SignalID": "NONE", "Polarity": "HAL_DMAMUX_REQ_GEN_RISING", "RequestNumber": "1",
       "SyncSignalID": "NONE", "SyncPolarity": "HAL_DMAMUX_SYNC_NO_EVENT", "SyncEnable": "DISABLE",
       "EventEnable": "DISABLE", "SyncRequestNumber": "1"}
for k, v in dma.items():
    kv(f"Dma.ADC1.0.{k}", v)
kv("Dma.ADC1.0.RequestParameters", ",".join(dma))
kv("Dma.Request0", "ADC1")
# TIM6: ADC sample clock. 260 MHz timer clock / 260 = 1 MHz tick, ARR sets rate (1 kHz scan default)
vpin("VP_TIM6_VS_ClockSourceINT", "TIM6_VS_ClockSourceINT", "Enable_Timer")
ipparams("TIM6", {"Prescaler": "259", "Period": "999", "TIM_MasterOutputTrigger": "TIM_TRGO_UPDATE"})

# ---------------------------------------------------------------- DAC1 (OUT1 PA4, OUT2 PA5 -> OPA buffers -> SMA)
pin("PA4", "COMP_DAC11_group", label="DAC1_OUT1")
pin("PA5", "COMP_DAC12_group", label="DAC1_OUT2")
kv("SH.COMP_DAC11_group.0", "DAC1_OUT1,DAC_OUT1")
kv("SH.COMP_DAC11_group.ConfNb", "1")
kv("SH.COMP_DAC12_group.0", "DAC1_OUT2,DAC_OUT2")
kv("SH.COMP_DAC12_group.ConfNb", "1")
ipparams("DAC1", {"DAC_Channel-DAC_OUT2": "DAC_CHANNEL_2",
                  "DAC_Trigger-DAC_OUT1": "DAC_TRIGGER_T2_TRGO",
                  "DAC_Trigger-DAC_OUT2": "DAC_TRIGGER_T4_TRGO",
                  # External OPA2994/OPA301 buffers drive the SMA outputs; the
                  # internal buffer would stop the DAC ~0.2 V short of each rail.
                  "DAC_OutputBuffer-DAC_OUT1": "DAC_OUTPUTBUFFER_DISABLE",
                  "DAC_OutputBuffer-DAC_OUT2": "DAC_OUTPUTBUFFER_DISABLE"})
for idx, (req, inst) in enumerate([("DAC1_CH1", "DMA1_Stream1"), ("DAC1_CH2", "DMA1_Stream2")], start=1):
    d = dict(dma)
    d.update({"Instance": inst, "Direction": "DMA_MEMORY_TO_PERIPH",
              "PeriphDataAlignment": "DMA_PDATAALIGN_HALFWORD", "MemDataAlignment": "DMA_MDATAALIGN_HALFWORD",
              "Priority": "DMA_PRIORITY_MEDIUM"})
    for k, v in d.items():
        kv(f"Dma.{req}.{idx}.{k}", v)
    kv(f"Dma.{req}.{idx}.RequestParameters", ",".join(d))
    kv(f"Dma.Request{idx}", req)
kv("Dma.RequestsNb", "3")
for t in ("TIM2", "TIM4"):
    vpin(f"VP_{t}_VS_ClockSourceINT", f"{t}_VS_ClockSourceINT", "Internal")
    ipparams(t, {"Prescaler": "0", "Period": "2599", "TIM_MasterOutputTrigger": "TIM_TRGO_UPDATE"})

# ---------------------------------------------------------------- RTC (LSE)
vpin("VP_RTC_VS_RTC_Activate", "RTC_VS_RTC_Activate", "RTC_Enabled")
vpin("VP_RTC_VS_RTC_Calendar", "RTC_VS_RTC_Calendar", "RTC_Calendar")

# ---------------------------------------------------------------- Crypto / CRC / RNG (kept from original ioc)
vpin("VP_CRC_VS_CRC", "CRC_VS_CRC", "CRC_Activate")
vpin("VP_CRYP_VS_CRYP", "CRYP_VS_CRYP", "CRYP_Activate")
ipparams("CRYP", {"Algorithm": "CRYP_AES_CTR", "KeySize": "CRYP_KEYSIZE_256B"})
vpin("VP_HASH_VS_HASH", "HASH_VS_HASH", "HASH_Activate")
ipparams("HASH", {"SecureHashAlgorithmType": "SHA256"})
vpin("VP_RNG_VS_RNG", "RNG_VS_RNG", "RNG_Activate")
vpin("VP_MEMORYMAP_VS_MEMORYMAP", "MEMORYMAP_VS_MEMORYMAP", "CurAppReg")
vpin("VP_IWDG1_VS_IWDG", "IWDG1_VS_IWDG", "IWDG_Activate")
ipparams("IWDG1", {"Prescaler": "IWDG_PRESCALER_64", "Reload": "2000"})   # 32 kHz/64 -> 4 s
vpin("VP_DTS_VS-DTS", "DTS_VS-DTS", "DTS")

# ---------------------------------------------------------------- Azure RTOS (ThreadX, USBX CDC-ACM, FileX/SD)
AZ = "STMicroelectronics.X-CUBE-AZRTOS-H7.3.6.0"
kv("Mcu.ThirdParty0", AZ)
kv("Mcu.ThirdPartyNb", "1")
kv(f"{AZ}_IsAnAzureRtosMw", "true")
vpin("VP_STMicroelectronics.X-CUBE-AZRTOS-H7_VS_RTOSJjThreadX_6.4.0_3.6.0",
     "STMicroelectronics.X-CUBE-AZRTOS-H7_VS_RTOSJjThreadX_6.4.0_3.6.0", "RTOSJjThreadX")
vpin("VP_STMicroelectronics.X-CUBE-AZRTOS-H7_VS_USBJjUSBX_6.4.0_3.6.0",
     "STMicroelectronics.X-CUBE-AZRTOS-H7_VS_USBJjUSBX_6.4.0_3.6.0", "USBJjUSBX")
vpin("VP_STMicroelectronics.X-CUBE-AZRTOS-H7_VS_FileOoSystemJjFileX_6.4.0_3.6.0",
     "STMicroelectronics.X-CUBE-AZRTOS-H7_VS_FileOoSystemJjFileX_6.4.0_3.6.0", "FileOoSystemJjFileX")
vpin("VP_STMicroelectronics.X-CUBE-AZRTOS-H7_VS_FileOoSystemJjInterfaces_3.6.0_3.6.0",
     "STMicroelectronics.X-CUBE-AZRTOS-H7_VS_FileOoSystemJjInterfaces_3.6.0_3.6.0", "FileOoSystemJjInterfaces")
az = {
    "AZRTOS_APP_MEM_ALLOCATION_METHOD": "1",
    "TX_APP_MEM_POOL_SIZE": "131072",
    "TX_TIMER_TICKS_PER_SECOND": "1000",
    "ThreadXCcRTOSJjThreadXJjCore": "true",
    "USBXCcUSBJjUSBXJjCoreSystem": "true",
    "USBXCcUSBJjUSBXJjUXOoDeviceOoCoreStack": "true",
    "USBXCcUSBJjUSBXJjUXOoDeviceOoControllers": "true",
    "USBXCcUSBJjUSBXJjUXOoDeviceOoClassOoCDCOoACM": "true",
    "UX_APP_MEM_POOL_SIZE": "32*1024",
    "USBX_SYS_SIZE": "16*1024",
    "UX_DEVICE_SIDE_ONLY": "1",
    "UX_SLAVE_REQUEST_DATA_MAX_LENGTH": "512",
    "USBD_PID": "22336",
    "USBD_MANUFACTURER_STRING": "UBSEDS",
    "USBD_PRODUCT_STRING": "H7 Prototype",
    "USBD_SERIAL_NUMBER": "H7PROTO001",
    "USBD_CDCACM_EPINCMD_ADDR": "2",
    "USBD_CDCACM_EPIN_ADDR": "1",
    "FileXCcFileOoSystemJjFileXJjCore": "true",
    "InterfacesCcFileOoSystemJjFileXOoSDOointerface": "true",
    "FX_APP_MEM_POOL_SIZE": "8*1024",
    "FILEX_APPLICATION_THREAD_STACK_SIZE": "8192",
    "FX_SD_GLUE_FUNCTION_IMPLEMENTATION": "HAL_DMA_API",
    "SD_INSTANCE": "0",
    "FX_DRIVER_SD_INIT": "1",
}
ipparams(AZ, az)
kv(f"{AZ}.RTOSJjThreadX_Checked", "true")
kv(f"{AZ}.USBJjUSBX_Checked", "true")
kv(f"{AZ}.FileOoSystemJjFileX_Checked", "true")
kv(f"{AZ}.FileOoSystemJjInterfaces_Checked", "true")
kv(f"{AZ}_SwParameter", "".join(f"{k}\\:true;" for k in az if k.startswith(("ThreadXCc", "USBXCc", "FileXCc", "InterfacesCc"))))

# ---------------------------------------------------------------- memory control / status GPIO
pin("PF14", "GPIO_Output", label="FLASH_RESETn",
    gpio={"PinState": "GPIO_PIN_SET", "GPIO_Speed": "GPIO_SPEED_FREQ_LOW"})
pin("PB11", "GPIO_Input", label="FLASH_RSTOn", gpio={"GPIO_PuPd": "GPIO_NOPULL"})   # R32 pull-up
pin("PD15", "GPXTI15", label="FLASH_INTn",
    gpio={"GPIO_ModeDefaultEXTI": "GPIO_MODE_IT_FALLING"})  # R59 pull-up
kv("SH.GPXTI15.0", "GPIO_EXTI15")
kv("SH.GPXTI15.ConfNb", "1")
pin("PD13", "GPIO_Output", label="RAM_RESETn",
    gpio={"PinState": "GPIO_PIN_SET", "GPIO_Speed": "GPIO_SPEED_FREQ_LOW"})

# ---------------------------------------------------------------- status LEDs (3x RGB via 2N7002, active high)
for p, l in [("PH6", "LED1"), ("PB13", "LED2"), ("PB14", "LED3"), ("PH9", "LED4"),
             ("PH10", "LED5"), ("PB12", "LED6"), ("PH12", "LED7"), ("PB15", "LED8"),
             ("PD8", "LED9")]:
    pin(p, "GPIO_Output", label=l, gpio={"PinState": "GPIO_PIN_RESET"})

# ---------------------------------------------------------------- NVIC
nvic = {
    "BusFault_IRQn": "true\\:0\\:0\\:false\\:false\\:true\\:false\\:false\\:false\\:false",
    "DebugMonitor_IRQn": "true\\:0\\:0\\:false\\:false\\:true\\:false\\:false\\:false\\:false",
    "HardFault_IRQn": "true\\:0\\:0\\:false\\:false\\:true\\:false\\:false\\:false\\:false",
    "MemoryManagement_IRQn": "true\\:0\\:0\\:false\\:false\\:true\\:false\\:false\\:false\\:false",
    "NonMaskableInt_IRQn": "true\\:0\\:0\\:false\\:false\\:true\\:false\\:false\\:false\\:false",
    "PendSV_IRQn": "true\\:0\\:0\\:false\\:false\\:false\\:false\\:false\\:false\\:false",
    "SVCall_IRQn": "true\\:0\\:0\\:false\\:false\\:false\\:false\\:false\\:false\\:false",
    "SysTick_IRQn": "true\\:0\\:0\\:false\\:false\\:false\\:false\\:false\\:true\\:false",
    "UsageFault_IRQn": "true\\:0\\:0\\:false\\:false\\:true\\:false\\:false\\:false\\:false",
    "TIM7_IRQn": "true\\:15\\:0\\:false\\:false\\:true\\:false\\:true\\:true\\:true",
    "OCTOSPI1_IRQn": "true\\:6\\:0\\:true\\:false\\:true\\:true\\:true\\:true\\:true",
    "OCTOSPI2_IRQn": "true\\:6\\:0\\:true\\:false\\:true\\:true\\:true\\:true\\:true",
    "SDMMC1_IRQn": "true\\:5\\:0\\:true\\:false\\:true\\:true\\:true\\:true\\:true",
    "FDCAN1_IT0_IRQn": "true\\:5\\:0\\:true\\:false\\:true\\:true\\:true\\:true\\:true",
    "FDCAN1_IT1_IRQn": "true\\:5\\:0\\:true\\:false\\:true\\:true\\:true\\:true\\:true",
    "UART4_IRQn": "true\\:7\\:0\\:true\\:false\\:true\\:true\\:true\\:true\\:true",
    "USART2_IRQn": "true\\:7\\:0\\:true\\:false\\:true\\:true\\:true\\:true\\:true",
    "OTG_HS_IRQn": "true\\:7\\:0\\:true\\:false\\:true\\:true\\:true\\:true\\:true",
    "DMA1_Stream1_IRQn": "true\\:6\\:0\\:true\\:false\\:true\\:false\\:true\\:true\\:true",
    "DMA1_Stream2_IRQn": "true\\:6\\:0\\:true\\:false\\:true\\:false\\:true\\:true\\:true",
    "DMA1_Stream0_IRQn": "true\\:6\\:0\\:true\\:false\\:true\\:false\\:true\\:true\\:true",
    "EXTI15_10_IRQn": "true\\:8\\:0\\:true\\:false\\:true\\:true\\:true\\:true\\:true",
}
for k, v in nvic.items():
    kv(f"NVIC.{k}", v)
kv("NVIC.ForceEnableDMAVector", "true")
kv("NVIC.PriorityGroup", "NVIC_PRIORITYGROUP_4")
kv("NVIC.TimeBase", "TIM7_IRQn")
kv("NVIC.TimeBaseIP", "TIM7")

# ---------------------------------------------------------------- IP list
ips = ["ADC1", "CORTEX_M7", "CRC", "CRYP", "DAC1", "DEBUG", "DMA", "FDCAN1", "HASH",
       "MEMORYMAP", "NVIC", "OCTOSPI1", "OCTOSPI2", "RCC", "RNG", "RTC", "SDMMC1", "SYS",
       "TIM2", "TIM4", "TIM6", "UART4", "USART2", "USB_OTG_HS", "IWDG1", "DTS"]
for i, ip in enumerate(ips):
    kv(f"Mcu.IP{i}", ip)
kv("Mcu.IPNb", str(len(ips)))
for i, p in enumerate(pins):
    kv(f"Mcu.Pin{i}", p)
kv("Mcu.PinsNb", str(len(pins)))

with open(out, "w") as f:
    f.write("#MicroXplorer Configuration settings - do not modify\n")
    for k in sorted(K):
        f.write(f"{k}={K[k]}\n")
print(f"wrote {out}: {len(pins)} pins, {len(ips)} IPs")
