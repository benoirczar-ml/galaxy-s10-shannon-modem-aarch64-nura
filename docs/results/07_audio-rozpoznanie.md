# 07 – Audio: rozpoznanie (2026-12-21)

## Sprzęt (DT Androida)
- ABOX `samsung,abox` @0x18c50000 (+ abox-core z PMU 0x2d80/0x2da0/0x2da4, GIC, RDMA/WDMA, UAIF, VSS,
  effect), SysMMU `sysmmu_aud` @0x18E00000, zegary pll/pll1/audif/dmic/bus/cnt (CMU_AUD).
- Kodek Cirrus CS47L93 (Madera, SPI), maszyna `samsung,beyond-madera`, wzmacniacze 2× CS35L40,
  haptyka CS40L25.

## Jak idzie głos w rozmowie
CP ↔ **VSS** (firmware z radio.img – ładujemy je do regionu VSS przy starcie CP) **wykonywany na rdzeniu ABOX**.
AP: sterownik ABOX mapuje region VSS przez SysMMU (IOVA_VSS_FIRMWARE/PARAMETER), wysyła
ABOX_START_VSS; VSS kieruje dźwięk przez UAIF do kodeka. Sterownik `abox_vss.c` po stronie AP ma ~100 linii
(tylko zeruje magic @VSS+0x500000). **Bez działającego ABOX nie ma głosu – brak obejścia.**
RIL steruje dźwiękiem rozmowy przez IPC SND 0x0901–0x090F (ścieżka, głośność, mute, zegar, tryb).

## Firmware (z partycji vendor, kopia na telefonie ~/cp/audio-fw, prywatne)
calliope_sram/dram(_2).bin, AP*_AUDIO_SLSI.bin, cs47l93-dsp1-trace.wmfw, cs35l40-*-spk-prot.*,
mixer_paths.xml, audio_*.xml, calliope2.dt.

## Mainline (7.4-rc6, ten kernel)
- Brak karty dźwiękowej (PulseAudio: auto_null).
- MFD_MADERA_SPI + CS47L92 (obsługuje CS47L93) wkompilowane, ale brak węzła DT; SND_SOC_CS47L92 / CS35L41 wyłączone.
- EXYNOS_IOMMU i EXYNOS_PM_DOMAINS są, ale brak węzłów sysmmu_aud / pd_aud w DT.
- Zegary: tylko zasilanie z CMU_TOP (cmu_aud_cpu, dsps_aud); **brak sterownika CMU_AUD**.
- ABOX: brak; w jądrze Samsunga ~22 tys. linii (abox.c 3,1k, abox_cmpnt_v20 5,1k, soc 1,9k…) pod API 4.14.

## Co trzeba (kolejność)
1. CMU_AUD (PLL_AUD + mux/div/gate) i domena zasilania AUD w DT.
2. SysMMU AUD w DT; sprawdzić, czy mainline exynos-iommu obsłuży tę wersję.
3. Minimalny ABOX: zasilenie rdzenia (PMU), firmware calliope, GIC/IPC, RDMA/WDMA, UAIF, START_VSS.
   Pierwszy kamień milowy: rdzeń ABOX uruchamia firmware i odpowiada na IPC.
4. CS47L93 (DT + SPI + zasilania/GPIO) + maszyna; CS35L40 (sprawdzić sterownik).
5. Rozmowy: IPC SND z demona + konfiguracja ABOX/VSS (mixer_paths.xml) + UCM/callaudiod.
Ryzyko: zawieszenia SoC przy uruchamianiu ABOX (watchdog działa).
