# j2corelte-mainline-kernel

Mainline Linux 6.12 kernel sources for the Samsung Galaxy J2 Core (SM-J260F, Exynos 7570), used by the [j2corelte-mainline](https://github.com/pixelpixys/j2corelte-mainline) LineageOS 24.0 device tree.

## Config and DTS

- Defconfig: `arch/arm64/configs/j2corelte_defconfig`
- Device tree source: `arch/arm64/boot/dts/exynos/exynos7570-j2corelte.dts`
- Kernel release: `6.12.0-mainline-j2corelte-pixys`

## Build

```sh
git submodule update --init --recursive
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- j2corelte_defconfig
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j$(nproc) Image dtbs
```

`KernelSU` is included as a submodule (`drivers/kernelsu` points to `KernelSU/kernel`).
