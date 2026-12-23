Orange Pi 5 Plus (``orangepi5-plus``)
=====================================

The Orange Pi 5 Plus is a single board computer with the Rockchip RK3588 SoC.

Supported devices
-----------------

* Four Cortex-A55 and four Cortex-A76 cores (at most 8 CPUs, the A55 come
  first), up to 32 GiB of RAM
* GICv3 with two Interrupt Translation Services
* PSCI and an SCMI server, in place of the EL3 firmware
* Clock and reset unit, general register files (storage only)
* Power management unit with the power domains
* 10 UARTs, 5 SPI and 9 I2C controllers, 5 GPIO banks, 3 PL330 DMA controllers
* Timers, watchdog and random number generator
* RK806 and RK8602 regulators, HYM8563 real time clock
* SD card and eMMC
* VOP2 display controller with its IOMMU, HDMI output 0
* Two USB 2 (EHCI/OHCI) and two USB 3 (DWC3) host controllers
* Five PCI Express controllers behind an SMMUv3

Missing devices
---------------

* RTL8125 Ethernet controllers. ``-nic`` puts an ``e1000e`` card in the place
  of each of them.
* GPU, NPU, video codecs, camera, HDMI input, second HDMI output, DisplayPort
* Audio, SPI flash, SARADC, thermal sensors
* EL3 firmware: secure world software cannot be run

The display controller supports RGB layers only and refreshes at 60 Hz whatever
the mode. YUV and AFBC layers, gamma and colour correction are not implemented.

Boot options
------------

The machine boots a Linux kernel directly. The device tree is not generated and
has to be given with ``-dtb``:

.. code-block:: bash

  $ qemu-system-aarch64 -M orangepi5-plus -m 4G -serial stdio \
      -kernel Image -dtb rk3588-orangepi-5-plus.dtb \
      -append "console=ttyS2,1500000n8 root=/dev/mmcblk1 rootwait" \
      -drive if=sd,index=0,file=sd.img,format=raw

The first serial port is UART2, the debug console of the board. The SD card is
drive index 0, the eMMC index 1. Linux may number them in either order.

PCI Express devices are plugged into the buses ``pcie3x4`` (the M.2 slot for
SSDs), ``pcie2x1l0`` (the M.2 slot for WiFi cards), ``pcie2x1l1`` and
``pcie2x1l2`` (Ethernet). ``pcie3x2`` is not connected on the board. For
example, an NVMe drive:

.. code-block:: bash

  -drive if=none,id=ssd,file=nvme.img,format=raw \
  -device nvme,bus=pcie3x4,serial=1,drive=ssd

The USB 2 ports are the buses ``usb-bus.0`` and ``usb-bus.1``, the USB 3 ports
``usb-bus.2`` and ``usb-bus.3``.
