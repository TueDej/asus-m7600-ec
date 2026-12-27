> [!WARNING]
> **This project was totally vibe-coded. Use at your own risk. It might actually blow out your fans or melt your chips (:**

# asus-m7600-ec

Standalone Linux `hwmon` kernel module for the **ASUS Vivobook Pro 16X M7600** (currently live-verified on **M7600QE**, BIOS `M7600QE.312`) providing direct dual-fan PWM control, 1-RPM tachometer telemetry, and EC temperature sensors on the ITE **IT5125E** Embedded Controller.

## Supported Hardware

| Board | Verified BIOS | EC Silicon | Interface |
|---|---|---|---|
| `M7600QE` | `M7600QE.312` | ITE IT5125E (`0x5125`) | I2EC ports `0x0381`–`0x0383` |

- Synchronizes with ACPI AML using `\_SB.PCI0.SBRG.EC0.CMUT` (outer) and the ACPI Global Lock (inner), always restoring `BRAH` (`0x0381`) to `0xC9` before unlocking. Exclusive `request_region()` is intentionally omitted for compatibility with the DSDT `BRIH`/`BRAM` `SystemIO` `OperationRegion`s (matching mainline `asus-ec-sensors`).
- Never accesses NVIDIA PCI config space or NVML, preserving Optimus RTD3 (`D3cold`).

## Sysfs `hwmon` ABI

Find the device path with:

```sh
HWMON=$(grep -l '^asus_m7600_ec$' /sys/class/hwmon/hwmon*/name | xargs dirname)
```

| Attribute | Mode | Description |
|---|---|---|
| `fan1_input` / `fan1_label` | `0444` | CPU fan RPM (`cpu_fan`). Mirrored to `asus-nb-wmi` (`0xC99C`–`0xC99D`) in manual mode. |
| `fan2_input` / `fan2_label` | `0444` | GPU fan RPM (`gpu_fan`). Mirrored to `asus-nb-wmi` (`0xC99E`–`0xC99F`) in manual mode. |
| `pwm1` / `pwm2` | `0644` | Hardware PWM duty (`0`–`255`) for CPU (`DCR5`) / GPU (`DCR3`). Writable only when `pwm*_enable == 1` (`-EPERM` otherwise, `-EBUSY` if critically latched). |
| `pwm1_enable` / `pwm2_enable` | `0644` | `0`: hardware full-speed boost (`0xC0`), `1`: manual PWM (smooth handoff from live `DCR`), `2`: BIOS auto thermal loop. |
| `temp1_input` / `temp1_label` / `temp1_crit` | `0444` | `ec_cpu` (`ECPU`, °C × 1000) and critical boost latch threshold (`cpu_crit_c * 1000`). |
| `temp2_input` / `temp2_label` / `temp2_crit` | `0444` | `ec_gpu` (`EGPT`, °C × 1000; `0` when dGPU is RTD3-suspended) and critical boost latch threshold (`gpu_crit_c * 1000`). |
| `temp3_input` / `temp3_label` | `0444` | `ec_skin` (`ETS0`, °C × 1000). |

## Module Parameters

| Parameter | Type | Default | Range | Description |
|---|---|---|---|---|
| `cpu_crit_c` | `int` | `95` | `75`–`100` | CPU (`ECPU`) critical hardware-boost latch threshold in °C (clamped if out of range). |
| `gpu_crit_c` | `int` | `87` | `70`–`95` | GPU (`EGPT`) critical hardware-boost latch threshold in °C (clamped if out of range). |
| `auto_on_resume` | `bool` | `false` | `0`/`1` | Stay in BIOS auto after suspend/resume instead of re-applying saved manual/boost state. |
| `force` | `bool` | `false` | `0`/`1` | Bypass DMI/BIOS version check (`0x5125` chip ID and `CTR0 == 0xFF` remain mandatory). |

## Safety Mechanisms

- **Non-intrusive probe:** Reads initial fan state without modifying EC registers.
- **1 Hz thermal & drift guard (`delayed_work`):** Active only when a fan is in manual mode or critically latched.
  - Latches full-speed boost (`0xC0`, `DCR = 0xFF`) if `ECPU >= cpu_crit_c`, `ECPU` is invalid for 3 consecutive ticks, or `EGPT >= gpu_crit_c`.
  - Releases with 5°C hysteresis (`<= crit - 5`).
  - Re-asserts manual PWM if the EC resets flags or `DCR` (e.g., `Fn+F` or AC plug/unplug).
- **Lifecycle restore:** Automatically restores both fans to BIOS auto on module unload (`rmmod`), suspend/hibernate, shutdown, reboot, and kernel panic (best-effort lock-free emergency path).

## Build & Void Linux Installation

### Build locally

```sh
make
modinfo ./asus_m7600_ec.ko
```

### Load / test

Ensure no userspace `/dev/port` EC fan daemon is running first:

```sh
sudo insmod ./asus_m7600_ec.ko
sensors asus_m7600_ec-*
sudo dmesg | grep -i asus_m7600_ec
```

### Install with DKMS

```sh
sudo make install-dkms
dkms status
sudo modprobe asus_m7600_ec
```

To remove DKMS registration and sources:

```sh
sudo make uninstall-dkms
```

### Boot auto-loading (Void Linux `runit`)

Void Linux loads modules listed in `/etc/modules-load.d/*.conf` via `/etc/runit/core-services/02-kmods.sh`:

```sh
sudo install -m 644 asus-m7600-ec.conf /etc/modules-load.d/asus-m7600-ec.conf
modules-load -n -v
```

## Troubleshooting

- **`untested BIOS ... refusing to load without force=1`**: Confirm your BIOS version with `cat /sys/class/dmi/id/bios_version`. Only pass `force=1` after confirming the EC register map matches your BIOS.
- **`pwm1: Operation not permitted` (`-EPERM`)**: Enable manual mode first with `echo 1 | sudo tee "$HWMON/pwm1_enable"`.
- **`pwm1: Device or resource busy` (`-EBUSY`)**: A critical thermal latch is active. Wait for temperature to drop below `crit - 5°C`, or write `2` to `pwm*_enable` to hand control back to BIOS auto immediately.
- **ACPI mutex/lock timeouts in `dmesg`**: Ensure no other process is accessing `/dev/port` offsets `0x0381`–`0x0383`.
