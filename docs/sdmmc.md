# SD/MMC

`dev/sdmmc` is the card side of SD and eMMC support: it identifies whatever is in a slot,
picks the fastest bus mode the card and the host controller share, and publishes the card
through `lib/bio`. It knows nothing about any particular controller. A host controller
driver implements the small interface in `dev/sdmmc/host.h` and registers itself: the
generic SD Host Controller driver in `dev/sdmmc/sdhci`, and `platform/stm32f7xx/sdmmc` for
the controller of the stm32f7, which is not an SDHCI one.

## Layers

```
lib/bio (bdev_t)               block devices, partitions, file systems
   ^
dev/sdmmc                      identification, bus mode selection, block I/O, boot partitions
   |  sdmmc::host              request() / set_ios() / execute_tuning() / card_busy()
dev/sdmmc/sdhci                SDHCI 2.00 .. 4.20: PIO and ADMA2, clock, power, UHS, tuning
   |  sdhci_platform_ops       C hooks: init, post_reset, set_base_clock, set_timing, execute_tuning
   |-- dev/sdmmc/sdhci/dwcmshc.cpp   DesignWare DWC_mshc PHY, delay lines, phase tuning, HS400 DLL
   |-- dev/sdmmc/sdhci/pci           the sdhci-pci attachment qemu presents
platform/<soc>/mmc.c           resets, clocks, PHY parameters, the two config structs
```

The core serializes everything on a slot with one mutex, so a host driver never sees two
requests at once and never has to re-enter the core. A request is one command with an
optional single data buffer: a kernel virtual address that the host splits into physical
runs itself (`vm_va_to_pa_runs()`), which keeps the core free of any `kernel/vm`
dependency. Bus state travels as a complete `sdmmc::ios` and the host orders the register
writes, since that order (clock stop, mode, voltage, clock start) is controller specific.

## What the core does

- **SD**: CMD0, CMD8, ACMD41 with HCS/XPC and S18R when the host can do 1.8V, the CMD11
  voltage switch (with a power cycle and retry at 3.3V if it fails), CID, RCA, CSD (v1
  byte addressed, v2 block addressed), SCR, 4 bit, high speed, and the UHS-I modes
  SDR104 > DDR50 > SDR50 > SDR25 with tuning where the host asks for it, stepping down a
  mode when tuning fails.
- **MMC**: CMD1 with sector addressing, CID, RCA 1, CSD, EXT_CSD, 8 or 4 bit verified by
  reading EXT_CSD back over the new width, high speed, then HS400 enhanced strobe when
  the card and host offer it, otherwise HS200 with tuning and HS400 on top of that. If
  any of those fails the card is identified again and left at high speed. Boot
  partitions appear as `<name>boot0` and `<name>boot1`; RPMB is not exposed.
- **Block I/O**: CMD17/18/24/25 chunked to the host's `max_request_bytes`, ended with
  the host's auto CMD23 when it has it, otherwise the core's own CMD23 or CMD12. A card
  reports a refused or failed write in the next response, so the core checks its CMD12
  and follows every write with CMD13. Auto CMD12 is not used: its response can hide such
  an error. After an error the card is brought back to the transfer state, with CMD12 if
  need be, and the piece is tried once more if that worked.
- Refused: an eMMC in native 4KB sector mode, which takes only aligned groups of 8 sectors,
  and a byte addressed card that claims more than 4GB.
- A rescan publishes new block devices. A handle opened before it, such as that of a mounted
  file system, stays valid until it is closed but every access fails.
- Devices are named after the host (`sd0`, `mmc0`, `sdhci0`). `lib/partition` scans them
  when it is in the build (MBR and GPT).

Console: `sdmmc list`, `sdmmc info <host>`, `sdmmc rescan <host>`, `sdmmc retune <host>`,
and for SDHCI hosts `sdhci dump <host>` and `sdhci dma <host> on|off`. `bio rwtest` writes
and restores a range, for exercising writes on a card whose contents matter.

## Adding a host

Derive from `sdmmc::host`, fill in a `sdmmc::caps` (bus widths, timings, voltages,
`max_request_bytes`, `dma_align`) and call `sdmmc::register_host()`; see the header
comment in `dev/sdmmc/include/dev/sdmmc/host.h`. For an SDHCI part, fill in a
`sdhci_config` and call `sdhci_create()` from a platform init hook instead; the comment
at the top of `dev/sdmmc/sdhci/include/dev/sdmmc/sdhci.h` has the shape. The hooks are
where SoC specifics go: `platform/eic7700/mmc.c` is the worked example, with the SYSCRG
clock and resets, the handshake registers and the PHY settings for the DesignWare core.

Two flags deserve a mention. `SDHCI_FLAG_NONCOHERENT_DMA` is for a controller that does
not snoop the cpu caches: the driver then cleans and invalidates around every transfer,
only DMAs buffers aligned to `dma_align`, and copies everything else through an aligned
bounce buffer. `SDHCI_FLAG_FIXED_1V8` says the I/O lines are wired at 1.8V (a soldered
eMMC), so identification starts there and no CMD11 is ever sent.

## Testing

`dev/sdmmc/test` drives the core against a scripted fake host, so the identification and
mode selection paths (including the 1.8V switch, tuning fallbacks and HS400) run under
`ut all` on every architecture with no hardware.

The real driver runs under qemu on the PCI SDHCI: `scripts/do-qemux86 -6 -D sd.img` and
`scripts/do-qemuriscv -6S -D sd.img` attach an SD card, `-E emmc.img` an eMMC with 1 MiB
boot partitions, and `SDHCI_PROPS=...` in the environment passes controller properties
(`sd-spec-version=3,uhs=1` for the v3 register path, `capareg=0x157834b4` for 64 bit
ADMA2, `capareg=0x057c34b4` for an 8 bit bus). qemu models SDHCI 2/3 only, with no CMD11,
no tuning and no HS200, and does not implement auto CMD23 (the driver notices), so the UHS and HS400 paths are only covered by the fake host and
by hardware.

On the HiFive Premier P550 both controllers are verified: the microSD at SDR104 and the
eMMC at HS400 enhanced strobe. `target/hifive-premier-p550/README.md` has the recipe.

On the stm32f746g-disco the microSD slot runs at high speed, 48 MHz and 4 bits, the most its
controller does.
