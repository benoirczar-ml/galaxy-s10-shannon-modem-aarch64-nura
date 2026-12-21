# S5000AP CPIF staging port

This directory is the first code stage of the modem port. It deliberately
does not release or boot the CP. It maps the CP resources, parses the modem
`MEM` table, prepares an ISSR mailbox, and observes the CP-to-AP wakeup IRQ.

## Device Tree contract

The driver expects four memory resources in this order:

1. PMU CP registers (`0x15860000`, including CP control registers),
2. CP mailbox/ISSR (`0x15920000`, ISSR starts at `0x80`),
3. `AP2CP_CFG` (`0x15020000`, 4 bytes),
4. reserved `modem_if` memory (`0xf0000000`, `0x0b900000`).

It also expects an IRQ named `CP2AP_WAKEUP`. The remaining DIT IRQs will be
added when the SHM/SIPC layer is introduced.

Example node (the `interrupts` specifier must be adapted to the target DT
interrupt controller):

```dts
s5000ap_cpif: modem-cpif@15860000 {
	compatible = "samsung,exynos9820-s5000ap-cpif";
	reg = <0x0 0x15860000 0x4000>,
	      <0x0 0x15920000 0x180>,
	      <0x0 0x15020000 0x4>,
	      <0x0 0xf0000000 0x0b900000>;
	reg-names = "pmu", "issr", "ap2cp-cfg", "modem-if";
	interrupt-parent = <&gic>;
	interrupt-names = "CP2AP_WAKEUP";
	interrupts = <0 375 0>;
	status = "disabled";
};
```

The node is intentionally `disabled` until the board DT supplies the correct
IRQ encoding and confirms that the `modem_if` range is reserved.

## Safety boundary

The probe only maps, parses, and logs. It does not write `AP2CP_CFG=1`, call
the secure boot SMC, or enable CP execution. That boundary is intentional:
the earlier debugfs `release` test hard-locked both Wi-Fi and USB because the
SIPC/SHM stack was not initialized.

## External build

```sh
make -C /path/to/kernel-src M="$PWD/modem-port" \
	ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- modules
```

The current kernel checkout has no Exynos 9820 board DT. The existing U-Boot
tree does contain the active board DT at
`u-boot/dts/upstream/src/arm64/exynos/exynos9820-beyond1lte.dts`; the staging
fragment [exynos9820-beyond1lte-s5000ap-cpif.dtsi](./exynos9820-beyond1lte-s5000ap-cpif.dtsi)
is intended to be included there after validating the IRQ encoding.
