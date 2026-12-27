# Standalone Linux Kernel Module Plan: `asus-m7600-ec`

> [!IMPORTANT]
> This document is designed to be **100% self-contained**: a future agent can implement, build, test, and package the standalone `asus-m7600-ec` (`asus_m7600_ec.ko`) Linux `hwmon` kernel module relying solely on this specification. The module is named `asus-m7600-ec` so its DMI table can cleanly support other ASUS Vivobook Pro 16X M7600 variants in the future once verified (starting with the live-verified `M7600QE`).

---

# Part 1: Hardware Findings, ACPI Analysis & Machine State

## 1.1 Target Machine & OS Environment

| Field | Verified Value |
|---|---|
| **Laptop Model** | ASUS Vivobook Pro 16X M7600QE (AMD Ryzen + NVIDIA dGPU Optimus RTD3) |
| **DMI `sys_vendor`** | `ASUSTeK COMPUTER INC.` |
| **DMI `product_name`** | `Vivobook_ASUSLaptop M7600QE_M7600QE` |
| **DMI `product_family`** | `Vivobook` |
| **DMI `board_vendor`** | `ASUSTeK COMPUTER INC.` |
| **DMI `board_name`** | `M7600QE` |
| **DMI `bios_version`** | `M7600QE.312` |
| **DMI `bios_date`** | `05/29/2023` |
| **OS & Init** | **Void Linux** with `runit` (`sv`, `/etc/sv/`, `/var/service/`) and `xbps` — **not** `systemd` |
| **Boot Module Loading** | `/etc/runit/core-services/02-kmods.sh` invokes `modules-load` reading `/etc/modules-load.d/*.conf` |
| **Kernel** | `Linux 6.18.67_1 #1 SMP PREEMPT_DYNAMIC x86_64` |
| **Kernel Cmdline** | `root=UUID=... ro loglevel=4 resume=UUID=... pcie_aspm=force initrd=boot\initramfs-6.18.67_1.img` *(hibernation enabled via `resume=`)* |
| **Compiler & Headers** | `gcc (GCC) 14.2.1 20250405` (exact match to `CONFIG_CC_VERSION_TEXT`), `/lib/modules/6.18.67_1/build` → `/usr/src/kernel-headers-6.18.67_1` |
| **Installed Tools** | `gcc`, `make`, `dkms`, `iasl`, `acpidump` |
| **Kernel Lockdown & Module Signing** | `/sys/kernel/security/lockdown` = `[none] integrity confidentiality`; `CONFIG_MODULE_SIG=y`, `# CONFIG_MODULE_SIG_FORCE is not set` (unsigned out-of-tree modules load cleanly) |
| **Active DKMS Modules** | `acpi_call/1.2.2` and `nvidia/580.196.07` actively managed by `dkms` across `6.18.43_1`..`6.18.67_1` |
| **Debugfs** | Not mounted at `/sys/kernel/debug` by default on Void Linux |
| **NVIDIA Optimus / RTD3** | Discrete NVIDIA GPU uses RTD3 runtime PM (`power/runtime_status == suspended` in `D3cold`). **Never touch PCI config / NVML from this driver** so an idle dGPU stays suspended. |

### Current Running State on the Machine
- **Existing `hwmon` devices:**
  - `hwmon0`: `nvme`, `hwmon1`: `BAT0`, `hwmon2`: `amdgpu`, `hwmon3`: `AC0`, `hwmon4`: `acpitz`, `hwmon5`: `k10temp`, `hwmon6`: `asus` (`asus-nb-wmi`), `hwmon7`: `mt7921_phy0`.
  - `hwmon6` (`asus`, bound to `asus-nb-wmi`) exposes `fan1_input` (`cpu_fan`), `fan2_input` (`gpu_fan`), `pwm1_enable`, `pwm2_enable` — **no** `pwm1`/`pwm2` or `asus_custom_fan_curve` (WMI `0x00110024`/`0x00110025`/`0x00110032` return `-ENODEV`).
- **Userspace `/dev/port` Contention Check:** Before loading or testing the kernel module, verify no userspace fan-control daemon (under `/var/service/` or running manually) is accessing `/dev/port` ports `0x0381`–`0x0383`; stop any such daemon first so nothing competes with the driver's ACPI `CMUT` lock.

### Verified Linux `6.18.67_1` Exported Symbols & Header Signatures
All of the following were verified in `/usr/src/kernel-headers-6.18.67_1/Module.symvers` and headers:
- `devm_hwmon_device_register_with_info` (`EXPORT_SYMBOL_GPL`)
- `acpi_get_handle`, `acpi_acquire_mutex`, `acpi_release_mutex`, `acpi_acquire_global_lock`, `acpi_release_global_lock` (`EXPORT_SYMBOL`)
- `devm_register_reboot_notifier`, `register_reboot_notifier`, `unregister_reboot_notifier` (`EXPORT_SYMBOL`)
- `panic_notifier_list` (`EXPORT_SYMBOL`), `atomic_notifier_chain_register` (`EXPORT_SYMBOL_GPL`)
- `DEFINE_SIMPLE_DEV_PM_OPS(name, suspend_fn, resume_fn)` + `pm_sleep_ptr(...)` (`include/linux/pm.h`)
- `struct platform_driver`: `void (*remove)(struct platform_device *)` *(Linux 6.11+ void return signature)*
- `ACPI_WAIT_FOREVER` = `0xFFFF` (`u16`)

---

## 1.2 Embedded Controller Silicon & I/O Interface

- **EC Model:** **ITE IT5125E** (ITE Tech. Inc.)
- **Verified Silicon ID:** Reading `0x2000`–`0x2002` returns `ECHIPID1 = 0x51`, `ECHIPID2 = 0x25` (`ECHIPID = 0x5125`), `ECHIPVER = 0x02`.
- **Why legacy ACPI EC (`0x62`/`0x66`) does not work:** Although `ECDT` and `PNP0C09:00` (`\_SB_.PCI0.SBRG.EC0_`) claim `0x0062`/`0x0066`, `DSDT.dsl` defines **no** `OperationRegion(..., EmbeddedControl, ...)`. Reading `ec_sys` returns 256 bytes of `0x00`.
- **Why ASUS WMI fan control fails:** In `DSDT.dsl`, `DEVS(0x00110013)` (CPU fan) and `DEVS(0x00110014)` (GPU fan) both read/write EC offset `0x0030` (a BIOS copy-paste bug; GPU fan flags live at `0x0037` / `0xC620`).
- **Active EC Interface — Indirect 16-bit XRAM Bridge (I2EC) on I/O Ports `0x0381`–`0x0383`:**

| I/O Port | DSDT Name | Purpose |
|---|---|---|
| `0x0381` | `BRAH` | High address byte (256-byte XRAM/register page `0x00`..`0xFF`). **MUST ALWAYS BE RESTORED TO `0xC9` BEFORE UNLOCKING.** |
| `0x0382` | `BRAI` | Low address byte (offset `0x00`..`0xFF`). |
| `0x0383` | `BRAD` | 8-bit data read/write port. |

- **`/proc/ioports` status:** `0x0381`–`0x0383` is completely unclaimed inside `0000-03af : PCI Bus 0000:00` (no PNP or platform driver holds `request_region` on `0x0381`–`0x0383`).

---

## 1.3 Complete ACPI DSDT / SSDT Locking Audit

All ACPI tables (`DSDT` + `SSDT1`..`SSDT15`) were dumped and decompiled on the live machine (`BIOS M7600QE.312`):

1. **ACPI `OperationRegion` declarations (`DSDT.dsl` lines 7898–7909):**
   ```asl
   OperationRegion (BRIH, SystemIO, 0x0381, One)
   Field (BRIH, ByteAcc, Lock, Preserve) { BRAH, 8 }

   OperationRegion (BRAM, SystemIO, 0x0382, 0x02)
   Field (BRAM, ByteAcc, Lock, Preserve) { BRAI, 8, BRAD, 8 }
   ```
2. **ACPI Mutexes in `\_SB.PCI0.SBRG.EC0`:**
   - `Mutex (CMUT, 0x00)` — **The active mutex protecting `BRAH`/`BRAI`/`BRAD` (`0x0381`–`0x0383`)** across DSDT and `SSDT8` (battery `BIF*`/`BST*`, thermal `_TZ.RTMP`/`RCRT`/`RPSV`, fan `RTAH`, USB-C UCSI `_QAF`, `WEBC`/`REBC`, `RP2E`/`WP2E`, `GPWS`, `BCHG`, `BCLE`, `GBTT`, `SSDT8` `ECPU`/`EGPT`).
   - `Mutex (MU4T, 0x00)` — Protects SMM/EC command mailbox (`ECAC`/`ST*`/`RRAM`/`WRAM`), not `0x0381`–`0x0383`.
   - `Mutex (MUEC, 0x00)` — Declared, unused.
3. **AML methods that omit `CMUT`:**
   - Three places (`DSDT.dsl` line 6066 thermal profile `CNTD` update, and `SSDT8.dsl` lines 1148 & 1174 dGPU `_ON`/`_OFF` `CNTD` update) access `BRAH`/`CNTD` without acquiring `CMUT`, **but** still acquire the **ACPI Global Lock** automatically because `BRIH` and `BRAM` are declared `Field(..., Lock, Preserve)`.
4. **`BRAH == 0xC9` invariant:**
   - Across the entire DSDT and all 15 SSDTs, `BRAH` is **only ever set to `0xC9`**.
   - `SSDT8.dsl` line 1879 reads `\_SB.PCI0.SBRG.EC0.ECPU` under `CMUT` **without rewriting `BRAH`**, assuming `BRAH` is always left at `0xC9`.
5. **Suspend/Wake AML (`_PTS` → `EC0S`, `_WAK` → `EC0W`):**
   - Neither `EC0S` nor `EC0W` touches `0xC610`/`0xC620`. Thus manual EC state may persist across `s2idle`/S3 unless the kernel driver explicitly restores BIOS auto on suspend.

---

## 1.4 Verified IT5125E Register Map (M7600QE BIOS `.312`)

### Page `0x20` — IT5125E General Control (`GCTRL`)
| Address | Register | Verified Value | Purpose |
|---|---|---|---|
| `0x2000` | `ECHIPID1` | `0x51` | Chip ID high byte |
| `0x2001` | `ECHIPID2` | `0x25` | Chip ID low byte (`0x5125` = IT5125E) |
| `0x2002` | `ECHIPVER` | `0x02` | Chip revision |

### Page `0x18` — IT5125E Hardware PWM Peripheral (`0x1800`–`0x184F`)
Cycle time registers `CTR0` (`0x1801`) and `CTR1`–`CTR3` (`0x1841`–`0x1843`) are all `0xFF`, giving full 8-bit `0x00`–`0xFF` (`0`–`255`) duty resolution:

| Address | IT5125E Register | Verified Behavior |
|---|---|---|
| `0x1801` | `CTR0` | Cycle Time Register 0 (`0xFF`) |
| `0x1805` | `DCR3` | **GPU fan (`fan2`) hardware PWM duty (`0x00`–`0xFF`)**. Directly drives the GPU fan PWM pin. |
| `0x1807` | `DCR5` | **CPU fan (`fan1`) hardware PWM duty (`0x00`–`0xFF`)**. Directly drives the CPU fan PWM pin. |
| `0x181E`–`0x181F` | `F1TLRR`/`F1TMRR` | Raw CPU fan hardware tachometer counter (not needed when reading 1-RPM `0xC618`–`0xC619`). |
| `0x1820`–`0x1821` | `F2TLRR`/`F2TMRR` | Raw GPU fan hardware tachometer counter (not needed when reading 1-RPM `0xC628`–`0xC629`). |

### Page `0xC6` — ASUS Dual Fan Controller (`0xC610`–`0xC62F`, volatile SRAM)
CPU fan (`fan1`) and GPU fan (`fan2`) use identical 16-byte control structs:

| Offset | CPU (`0xC610`) | GPU (`0xC620`) | Verified Behavior |
|---|---|---|---|
| `+0x00` | `0xC610` (idle `0x85`) | `0xC620` (idle `0x8B`) | Control flags: **bit 7 (`0x80`)** = 1 Hz EC firmware fan loop enable (clear to halt firmware overwrites of `DCR5`/`DCR3`); **bit 6 (`0x40`)** = hardcoded 100% boost latch (`0xFF` when bit 7 is set). **ALWAYS preserve bits 5:0 on read-modify-write.** |
| `+0x01` | `0xC611` (`0x87`) | `0xC621` (`0x87`) | Thermal config flags (do not modify). |
| `+0x02` | `0xC612` | `0xC622` | Current EC fan-loop sensor temp (°C). |
| `+0x05` | `0xC615` | `0xC625` | Firmware shadow PWM duty (`0x00`–`0xFF`); copied to `DCR5`/`DCR3` only when bit 7 is set. Keep aligned on manual writes so returning to BIOS auto ramps smoothly. |
| `+0x06` | `0xC616` | `0xC626` | Boost PWM target (`0xFF`; overwritten back to `0xFF` by firmware when bit 6 is set). |
| `+0x08`–`+0x09` | `0xC618`–`0xC619` | `0xC628`–`0xC629` | **Live 16-bit LE tachometer RPM (1-RPM precision). Continues updating live even when bit 7 is cleared.** |

### Page `0xC9` — ASUS ACPI Telemetry Page (`BRAH = 0xC9`, volatile SRAM)
| Offset | DSDT Name | Description |
|---|---|---|
| `0x40`–`0x6F` | `WEBC`/`REBC` | **DO NOT READ OR WRITE** — EC block transfer mailbox. |
| `0x8E` | `CNTD` | Thermal profile flags (`0x80`=Balanced, `0x40`=Performance, `0x20`=Quiet). |
| `0x90` | `EPWS` | Power status (bit 0 = AC online). |
| `0x98` | `ECPU` | EC CPU temperature (°C, valid `< 0x80`). |
| `0x99` | `ECRT` | Critical temp threshold (°C, `103` on BIOS `.312`). |
| `0x9A` | `EPSV` | Passive temp threshold (°C, `102` on BIOS `.312`). |
| `0x9C`–`0x9D` | `THL0` / `THH0` | CPU fan RPM mirror (16-bit LE; read by `asus-nb-wmi` via `RTAH(0)`). Freezes when bit 7 is cleared unless mirrored from `0xC618`–`0xC619`. |
| `0x9E`–`0x9F` | `THL1` / `THH1` | GPU fan RPM mirror (16-bit LE; read by `asus-nb-wmi` via `RTAH(1)`). Freezes when bit 7 is cleared unless mirrored from `0xC628`–`0xC629`. |
| `0xC0` | `ETS0` | Chassis/skin temperature (°C, valid `< 0x80`). |
| `0xC1` | `EGPT` | EC GPU temperature (°C, valid `< 0x80`; reads `0` when dGPU is RTD3-suspended). |

### Measured Hardware PWM-to-RPM Reference (for Testing Expectations)
| PWM Byte (`0`–`255`) | Duty % | CPU Fan (`fan1`) RPM | GPU Fan (`fan2`) RPM | Notes |
|---|---|---|---|---|
| `0`–`71` (`0x00`–`0x47`) | `0–28%` | `0` | `0` | Off / dead zone |
| `77` (`0x4D`) | `30%` | `0` (stalls) | `0` (stalls) | Cannot start/sustain |
| `82` (`0x52`) | `32%` | `~2650` | `~2600` | Minimum clean startup |
| `89` (`0x59`) | `35%` | `~2886` | `~2789` | Safe quiet floor |
| `115` (`0x73`) | `45%` | `~3717` | `~3444` | Good medium test target |
| `128` (`0x80`) | `50%` | `~4060` | `~3756` | Medium-high |
| `255` (`0xFF`) | `100%` | `~7163` | `~6091` | Full boost (`0xC0`) |

### Ruled-Out Dead Ends (Do Not Re-Test)
- Clearing bit 7 (`0x80`) alone halts the EC's copy from `0xC615`/`0xC625` to hardware PWM—you **must** write `DCR5` (`0x1807`) / `DCR3` (`0x1805`) directly.
- Bit 6 (`0x40`) is hardcoded `0xFF` boost, not a variable manual mode (custom values in `+0x06` get overwritten back to `0xFF`).
- Bits 5:4 of `0xC610`/`0xC620` and `0xC611`/`0xC621` do not stop the 1 Hz EC thermal loop.
- Never leave bit 7 set while periodically overwriting `0xC615`/`0xC625` (causes EC fan-fighting wake pulses).

---

# Part 2: Kernel Module Implementation Specification

## 2.1 Project Directory & Deliverables

Create a standalone project directory (recommended: `/home/elso/codoin/asus-m7600-ec/`):

```text
asus-m7600-ec/
├── asus_m7600_ec.c        # Complete Linux hwmon platform driver
├── Makefile               # Kbuild build + clean + DKMS install/uninstall targets
├── dkms.conf              # Void Linux DKMS configuration
├── asus-m7600-ec.conf     # /etc/modules-load.d/ boot autoload file
└── README.md              # Usage, sysfs ABI, module params, DKMS install & troubleshooting
```

- **Module name:** `asus_m7600_ec` (`asus_m7600_ec.ko`; note `modprobe asus-m7600-ec` and `modprobe asus_m7600_ec` are equivalent in Linux)
- **`hwmon` chip name:** `asus_m7600_ec`
- **License:** `GPL` (`MODULE_LICENSE("GPL")`, required for `devm_hwmon_device_register_with_info` and `atomic_notifier_chain_register`)
- **Compiler flags:** `ccflags-y := -Wall -Wextra` in `Makefile` (must compile with **zero** warnings on Linux `6.18.67_1` + GCC `14.2.1`).

---

## 2.2 Driver Architecture & Initialization (`init` / `probe`)

Use a self-registered `platform_device` + `platform_driver` pattern (matching mainline x86 `hwmon` drivers like `asus-ec-sensors` / `dell-smm-hwmon` so `devm_*`, `dev_pm_ops`, `shutdown`, and sysfs device linkage work cleanly):

1. **Extensible Variant DMI Match Table (`dmi_system_id` + `MODULE_DEVICE_TABLE(dmi, asus_m7600_dmi_table)`):**
   - Structure each entry with a per-variant config struct (`driver_data`) holding `verified_bios`, EC port/register offsets, and ACPI mutex path so additional M7600 variants (e.g., `M7600QC`, `M7600QA`, etc.) can be added cleanly later without refactoring.
   - Initial verified entry:
     - `DMI_EXACT_MATCH(DMI_SYS_VENDOR, "ASUSTeK COMPUTER INC.")`
     - `DMI_EXACT_MATCH(DMI_BOARD_NAME, "M7600QE")`
     - `verified_bios = "M7600QE.312"`
   - If no DMI entry matches and `!force`, return `-ENODEV` without touching any I/O ports (if `force=1` with no DMI match, fall back to the M7600QE register descriptor after logging a prominent warning).
2. **BIOS Version Guard:**
   - Compare `dmi_get_system_info(DMI_BIOS_VERSION)` against the variant's `verified_bios` (`"M7600QE.312"`).
   - If NULL or mismatch:
     - When `!force`: log `pr_warn("asus_m7600_ec: untested BIOS '%s' (verified on %s); refusing to load without force=1\n", ...)` and return `-ENODEV`.
     - When `force=1`: log `pr_warn(...)` and continue to silicon verification.
3. **ACPI Mutex Handle Resolution (in `probe()`):**
   - Call `acpi_get_handle(NULL, "\\_SB.PCI0.SBRG.EC0.CMUT", &data->aml_mutex)`.
   - If `ACPI_FAILURE(status)`, log `dev_err()` and return `-ENODEV`.
4. **Live Silicon & PWM Sanity Check (in `probe()`):**
   - Under full EC lock, read `0x2000` (`id_hi`), `0x2001` (`id_lo`), `0x2002` (`ver`), and `0x1801` (`ctr0`).
   - Require `((id_hi << 8) | id_lo) == 0x5125` (mandatory even with `force=1` — never touch non-IT5125E hardware!) and `ctr0 == 0xFF`. Return `-ENODEV` on mismatch.
   - Log `dev_info(dev, "Detected ITE IT5125E (id=0x%04x ver=0x%02x, CTR0=0x%02x)\n", ...)`.
5. **Initial Fan State Sync (Non-Intrusive):**
   - Read live `0xC610`/`0xC620` flags and `DCR5`/`DCR3` (`0x1807`/`0x1805`) into per-fan driver state:
     - `(flags & 0xC0) == 0xC0` → mode `0` (boost), `target_pwm = 0xFF`
     - `(flags & 0x80) == 0x00` → mode `1` (manual), `target_pwm = live_dcr`
     - otherwise → mode `2` (BIOS auto), `target_pwm = live_dcr`
   - Do **not** modify any EC register during `probe()`.
6. **Register `hwmon` & Lifecycle Notifiers:**
   - `devm_hwmon_device_register_with_info(dev, "asus_m7600_ec", data, &asus_m7600_chip_info, NULL)`
   - `INIT_DELAYED_WORK(&data->guard_work, asus_m7600_guard_work_fn)` (schedule immediately only if a fan was already in manual mode at probe)
   - `devm_register_reboot_notifier(dev, &data->reboot_nb)`
   - `atomic_notifier_chain_register(&panic_notifier_list, &data->panic_nb)` (keep a module-global pointer for emergency restore; clear and unregister cleanly in `remove()`)

---

## 2.3 Race-Free I2EC Locking Protocol

### Lock Order (MUST NOT BE VIOLATED)
To match ACPI AML's exact locking hierarchy (`CMUT` outer → `Field(..., Lock)` Global Lock inner) with **zero possibility of deadlock**:

```c
struct asus_m7600_lock_ctx {
    u32 glk_handle;
};

static int asus_m7600_ec_lock(struct asus_m7600_data *data,
                              struct asus_m7600_lock_ctx *ctx)
{
    acpi_status st;

    mutex_lock(&data->lock);

    st = acpi_acquire_mutex(data->aml_mutex, NULL, 1000);
    if (ACPI_FAILURE(st)) {
        mutex_unlock(&data->lock);
        return -EBUSY;
    }

    st = acpi_acquire_global_lock(1000, &ctx->glk_handle);
    if (ACPI_FAILURE(st)) {
        acpi_release_mutex(data->aml_mutex, NULL);
        mutex_unlock(&data->lock);
        return -EBUSY;
    }

    return 0;
}

static void asus_m7600_ec_unlock(struct asus_m7600_data *data,
                                 struct asus_m7600_lock_ctx *ctx)
{
    /* CRITICAL INVARIANT: Always leave BRAH parked at 0xC9 for SSDT8/DSDT */
    outb(0xC9, EC_PORT_ADDR_HI);

    acpi_release_global_lock(ctx->glk_handle);
    acpi_release_mutex(data->aml_mutex, NULL);
    mutex_unlock(&data->lock);
}
```

### Low-Level Primitives (called only while `asus_m7600_ec_lock()` is held)
- `ec_raw_read_u8(u8 page, u8 reg)`: `outb(page, 0x381); outb(reg, 0x382); return inb(0x383);`
- `ec_raw_write_u8(u8 page, u8 reg, u8 val)`: `outb(page, 0x381); outb(reg, 0x382); outb(val, 0x383);`
- **Batching:** Keep multi-byte transactions (e.g., reading `RPM_LO`+`RPM_HI`, or read-modify-writing `FLAGS` + `DCR` + shadow `PWM`, or the 1 s thermal guard snapshot) inside a **single** `asus_m7600_ec_lock()` / `asus_m7600_ec_unlock()` pair so `BRAH` is restored once and compound updates are atomic with respect to ACPI.
- **Port ownership note:** Do **not** call exclusive `request_region(0x0381, 3, ...)` since `DSDT.dsl` declares `SystemIO` `OperationRegion`s at `0x0381`–`0x0383`; follow mainline `drivers/hwmon/asus-ec-sensors.c` by synchronizing via the ACPI mutex + Global Lock.

### Lock-Free Panic Emergency Path (Atomic Context Only)
```c
static void asus_m7600_emergency_restore_auto_nolock(void)
{
    static const u8 flag_regs[2] = { EC_REG_CPU_FLAGS, EC_REG_GPU_FLAGS };
    int i;

    for (i = 0; i < 2; i++) {
        u8 flags = ec_raw_read_u8(EC_PAGE_FAN, flag_regs[i]);
        u8 desired = (flags | EC_FLAG_FAN_ENABLE) & ~EC_FLAG_FAN_BOOST;
        ec_raw_write_u8(EC_PAGE_FAN, flag_regs[i], desired);
    }
    outb(EC_PAGE_DEFAULT, EC_PORT_ADDR_HI);
}
```

---

## 2.4 Standard `hwmon` Sysfs ABI Specification

Expose via `struct hwmon_channel_info`:
- `HWMON_CHANNEL_INFO(fan, HWMON_F_INPUT | HWMON_F_LABEL, HWMON_F_INPUT | HWMON_F_LABEL)`
- `HWMON_CHANNEL_INFO(pwm, HWMON_PWM_INPUT | HWMON_PWM_ENABLE, HWMON_PWM_INPUT | HWMON_PWM_ENABLE)`
- `HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT | HWMON_T_LABEL | HWMON_T_CRIT, HWMON_T_INPUT | HWMON_T_LABEL | HWMON_T_CRIT, HWMON_T_INPUT | HWMON_T_LABEL)`

### Exact Channel & Attribute Behavior

| Channel / Attribute | Mode | Read Behavior | Write Behavior |
|---|---|---|---|
| `fan1_input` / `fan1_label` (`"cpu_fan"`) | `0444` | `((u16)hi << 8) \| lo` from `0xC618`–`0xC619`. If CPU fan is in manual mode (`pwm1_enable == 1`) and RPM differs from last mirrored RPM, mirror into `0xC99C`–`0xC99D` (`THL0`/`THH0`). | N/A |
| `fan2_input` / `fan2_label` (`"gpu_fan"`) | `0444` | `((u16)hi << 8) \| lo` from `0xC628`–`0xC629`. Mirror into `0xC99E`–`0xC99F` (`THL1`/`THH1`) when GPU fan is in manual mode. | N/A |
| `pwm1` (CPU) / `pwm2` (GPU) | `0644` | Returns live hardware `DCR5` (`0x1807`) / `DCR3` (`0x1805`) in `0`–`255`. | Valid range `0`–`255` (else `-EINVAL`). If `crit_latched[ch]` is true → `-EBUSY`. If `mode[ch] != 1` (not manual) → `-EPERM`. Otherwise updates `target_pwm[ch]`, clears `0xC0` in `0xC610`/`0xC620` (preserving bits 5:0), writes `DCR5`/`DCR3`, and mirrors to shadow `0xC615`/`0xC625`. |
| `pwm1_enable` / `pwm2_enable` | `0644` | Returns `0` (boost), `1` (manual), or `2` (BIOS auto). *(If `crit_latched[ch]` is true, returns `0` to accurately reflect active full-speed hardware boost.)* | Valid values `0`, `1`, `2` (else `-EINVAL`).<br>• **`0` (boost):** Sets `0xC0` on `0xC610`/`0xC620`, writes `0xFF` to `DCR5`/`DCR3`.<br>• **`1` (manual):** If `crit_latched[ch]` is true → `-EBUSY`. If transitioning from `2` (auto) → `1` (manual), **read current live `DCR` first** and set `target_pwm[ch] = live_dcr` (smooth handoff, no sudden 0% drop). Clear `0xC0` (preserving bits 5:0), write `DCR` + shadow `0xC615`/`0xC625`, start 1 s `guard_work` if not running.<br>• **`2` (BIOS auto):** Sets `bit 7`, clears `bit 6` (preserving bits 5:0) so BIOS thermal loop immediately takes over (safe even during high temp), clears `crit_latched[ch]`, and cancels `guard_work` if neither fan is manual or latched. |
| `temp1_input` / `temp1_label` (`"ec_cpu"`) / `temp1_crit` | `0444` | `ECPU` (`0xC998`): if `raw >= 0x80` return `-ENODATA`, else `raw * 1000`. `temp1_crit` = `cpu_crit_c * 1000`. | N/A |
| `temp2_input` / `temp2_label` (`"ec_gpu"`) / `temp2_crit` | `0444` | `EGPT` (`0xC9C1`): if `raw >= 0x80` return `-ENODATA`, else `raw * 1000` (`0` when RTD3-suspended; never touches PCI/NVML). `temp2_crit` = `gpu_crit_c * 1000`. | N/A |
| `temp3_input` / `temp3_label` (`"ec_skin"`) | `0444` | `ETS0` (`0xC9C0`): if `raw >= 0x80` return `-ENODATA`, else `raw * 1000`. | N/A |

---

## 2.5 Module Parameters

All parameters are validated/clamped during module init:

| Parameter | Type | Default | Allowed Range | Behavior |
|---|---|---|---|---|
| `cpu_crit_c` | `int` | `95` | `75`–`100` (clamp & warn if out of range) | CPU (`ECPU`) critical hardware-boost latch threshold in °C |
| `gpu_crit_c` | `int` | `87` | `70`–`95` (clamp & warn if out of range) | GPU (`EGPT`) critical hardware-boost latch threshold in °C |
| `auto_on_resume` | `bool` | `false` | `0`/`1` | If `false`, re-apply saved manual/boost state on resume (after checking live temps); if `true`, stay in BIOS auto on resume until userspace re-enables manual mode |
| `force` | `bool` | `false` | `0`/`1` | Bypass DMI / BIOS `.312` version check (IT5125E chip ID `0x5125` + `CTR0 == 0xFF` remain mandatory) |

---

## 2.6 In-Kernel Critical Temp Guard & Lifecycle Fail-Safes

### 1. Periodic Guard Worker (`delayed_work`, 1000 ms interval)
- **Active only when needed:** Scheduled when at least one fan has `user_mode == 1` (manual) OR `crit_latched == true`. Stops itself cleanly when both fans are in BIOS auto (`2`) or user boost (`0`) with no critical latch active.
- **Single locked EC snapshot per tick:** Reads `ECPU` (`0xC998`), `EGPT` (`0xC9C1`), CPU/GPU `FLAGS` (`0xC610`/`0xC620`), `DCR5`/`DCR3` (`0x1807`/`0x1805`), and live RPMs (`0xC618`–`0xC619`, `0xC628`–`0xC629`).
- **CPU Critical Thermal Latch:**
  - Invalid `ECPU` (`raw == 0 || raw >= 0x80`) increments `cpu_invalid_ticks`; valid reading resets it to `0`.
  - **Trigger:** `(ecpu_valid && ecpu >= cpu_crit_c)` OR `cpu_invalid_ticks >= 3` → latch `0xC0` on `0xC610` + `DCR5 = 0xFF`, set `crit_latched[FAN_CPU] = true`, log `dev_warn()`.
  - **Release:** Only when `ecpu_valid && ecpu <= cpu_crit_c - 5` (5°C hysteresis) → clear `crit_latched[FAN_CPU]`, restore `user_mode[FAN_CPU]` (`target_pwm` if manual, or BIOS auto if switched to `2`), log `dev_info()`.
- **GPU Critical Thermal Latch:**
  - **Trigger:** `egpt > 0 && egpt < 0x80 && egpt >= gpu_crit_c` → latch `0xC0` on `0xC620` + `DCR3 = 0xFF`, set `crit_latched[FAN_GPU] = true`, log `dev_warn()`.
  - **Release:** Only when `egpt < 0x80 && egpt <= gpu_crit_c - 5` (includes `egpt == 0` when dGPU suspends) → clear `crit_latched[FAN_GPU]`, restore `user_mode[FAN_GPU]`, log `dev_info()`.
- **EC Drift Re-Assertion:**
  - For any fan with `user_mode == 1 && !crit_latched`: if `(flags & 0xC0) != 0` or `dcr != target_pwm` (e.g., user pressed `Fn+F` or plugged/unplugged AC), log `dev_info()` and re-assert manual mode (`flags & ~0xC0`, `DCR = target_pwm`, shadow `0xC615`/`0xC625 = target_pwm`).
- **`asus-nb-wmi` RPM Mirror:**
  - For any fan with `user_mode == 1 && !crit_latched`: if live `rpm != last_mirrored_rpm`, write `rpm` (16-bit LE) to `0xC99C`–`0xC99D` / `0xC99E`–`0xC99F`.

### 2. Kernel Lifecycle Hooks
- **`remove()` (module unload):**
  1. Unregister `panic_notifier` and clear module-global pointer.
  2. `cancel_delayed_work_sync(&data->guard_work)`.
  3. Restore both fans to BIOS auto (`bit 7 = 1, bit 6 = 0`) under `asus_m7600_ec_lock()`.
- **`DEFINE_SIMPLE_DEV_PM_OPS(asus_m7600_pm_ops, asus_m7600_suspend, asus_m7600_resume)`** (covers `s2idle`, S3 suspend, **and** hibernate freeze/thaw/poweroff/restore):
  - **`suspend`:** `cancel_delayed_work_sync(&data->guard_work)`, then restore both fans to **BIOS auto** under `asus_m7600_ec_lock()` (preserving `user_mode[]` and `target_pwm[]` in driver state).
  - **`resume`:**
    - Reset `rpm_mirrored` flags.
    - If `auto_on_resume == true`: set both fans' `user_mode = 2`, `crit_latched = false` (stay in BIOS auto).
    - If `auto_on_resume == false`: read `ECPU`/`EGPT` first; if hot, latch critical boost; otherwise re-apply saved `user_mode[]` + `target_pwm[]`, and restart `guard_work` if either fan is manual or latched.
- **`shutdown()` + `devm_register_reboot_notifier()`:**
  - `cancel_delayed_work_sync(&data->guard_work)` and restore both fans to BIOS auto under `asus_m7600_ec_lock()`.
- **`panic_notifier_list`:**
  - Calls lock-free `asus_m7600_emergency_restore_auto_nolock()` and returns `NOTIFY_DONE`.

---

## 2.7 Void Linux Packaging (`Makefile`, `dkms.conf`, `modules-load.d`)

### `Makefile`
- Standard out-of-tree Kbuild target (`obj-m += asus_m7600_ec.o`) using `KDIR ?= /lib/modules/$(shell uname -r)/build` and `ccflags-y := -Wall -Wextra`.
- Convenience targets: `all`, `clean`, `install-dkms`, `uninstall-dkms`.

### `dkms.conf`
```sh
PACKAGE_NAME="asus-m7600-ec"
PACKAGE_VERSION="0.1.0"
BUILT_MODULE_NAME[0]="asus_m7600_ec"
DEST_MODULE_LOCATION[0]="/extra"
AUTOINSTALL="yes"
```

### `asus-m7600-ec.conf` (for `/etc/modules-load.d/asus-m7600-ec.conf`)
```text
asus_m7600_ec
```

---

# Part 3: Safety-First Testing & Verification Plan

> [!CAUTION]
> **Pre-Flight Rules Before Running Any Live Hardware Test:**
> 1. **Ensure exclusive EC access:** Check `/var/service/` and running processes and stop any existing userspace `/dev/port` EC fan controller daemon before loading `asus_m7600_ec.ko` so nothing contends on `0x0381`–`0x0383`.
> 2. **Keep every live fan-override test bounded:** Use a `trap` in any test shell script to guarantee `pwm1_enable=2` and `pwm2_enable=2` (BIOS auto) are restored on exit/interrupt, and never leave fans at `0` under CPU/GPU load.
> 3. **Never run `nvidia-smi`** during RTD3 verification—read `/sys/bus/pci/devices/*/power/runtime_status` directly so the dGPU stays in `D3cold`.

## Stage 1 — Build & Static Verification (No Root Required)
1. Compile with `make` against `/lib/modules/6.18.67_1/build`:
   - **Pass criteria:** Exit code `0`, **zero** compiler warnings (`-Wall -Wextra`), **zero** `modpost` warnings.
2. Inspect module metadata with `modinfo ./asus_m7600_ec.ko`:
   - **Pass criteria:** Shows `license: GPL`, `alias: dmi:...ASUSTeK COMPUTER INC....M7600QE...`, and all 4 module parameters (`cpu_crit_c`, `gpu_crit_c`, `auto_on_resume`, `force`) with descriptions.

## Stage 2 — Safe Load & Read-Only Telemetry Verification
1. Stop any running userspace `/dev/port` fan daemon first.
2. Load module: `sudo insmod ./asus_m7600_ec.ko`
3. Check kernel log: `sudo dmesg | grep -i asus_m7600_ec`
   - **Pass criteria:** Logs DMI match (`M7600QE`), `Detected ITE IT5125E (id=0x5125 ver=0x02, CTR0=0xff)`, `hwmon` registered, and zero ACPI/mutex errors.
4. Locate sysfs path: `HWMON=$(grep -l '^asus_m7600_ec$' /sys/class/hwmon/hwmon*/name | xargs dirname)`
5. Verify all sysfs nodes exist and read cleanly:
   - `sensors asus_m7600_ec-*`
   - `head -n 1 "$HWMON"/fan* "$HWMON"/pwm* "$HWMON"/temp*`
   - **Pass criteria:**
     - `fan1_label`=`cpu_fan`, `fan2_label`=`gpu_fan`, `fan1_input`/`fan2_input` match actual fan speeds.
     - `pwm1_enable`=`2`, `pwm2_enable`=`2` (non-intrusive startup; fans stayed in BIOS auto).
     - `temp1_input` (`ec_cpu`) agrees within ~2–5°C of `k10temp`, `temp1_crit`=`95000`, `temp2_crit`=`87000`, `temp3_input` (`ec_skin`) plausible (25–60°C).
     - NVIDIA PCI `power/runtime_status` remains `suspended` (RTD3 preserved).
6. Stress-test ACPI `CMUT` coexistence (read-only):
   - Rapidly read `sensors` (including `BAT0`, `acpitz`, `asus`, `asus_m7600_ec`) in a 5-second loop and check `dmesg` for zero ACPI `AE_TIME` / `AE_ERROR` / lock timeout messages.

## Stage 3 — Bounded Live PWM & Error-Handling Verification
Run a short, self-restoring root test script (with `trap` to always restore `pwm1_enable=2` and `pwm2_enable=2` on exit):
1. **Write gating in BIOS auto mode:**
   - While `pwm1_enable == 2`, attempt `echo 115 > "$HWMON/pwm1"` → **must fail** with `EPERM` (`Operation not permitted`).
   - Attempt `echo 3 > "$HWMON/pwm1_enable"` and `echo 300 > "$HWMON/pwm1"` → **must fail** with `EINVAL`.
2. **Smooth Auto → Manual handoff:**
   - Record current `pwm1`, write `echo 1 > "$HWMON/pwm1_enable"`, immediately read `pwm1` → **must equal** previous live `DCR5` (no abrupt jump to 0).
3. **CPU Fan (`fan1`) Manual PWM + Zero Fighting:**
   - Write `echo 115 > "$HWMON/pwm1"` (~45%), wait 3 s, sample `pwm1`, `fan1_input`, and `hwmon6/fan1_input` (`asus-nb-wmi`) every 200 ms for 5 s:
     - **Pass criteria:** `pwm1` stays solidly at `115` (0 glitches), `fan1_input` stabilizes at `~3500–4000 RPM`, and `hwmon6/fan1_input` mirrors within 100 RPM.
   - Write `echo 0 > "$HWMON/pwm1"`, wait 4 s → **Pass criteria:** `pwm1` stays `0`, `fan1_input` coasts smoothly to `0` with zero wake pulses.
4. **GPU Fan (`fan2`) Manual PWM + Zero Fighting:**
   - Write `echo 1 > "$HWMON/pwm2_enable"`, `echo 115 > "$HWMON/pwm2"`, wait 3 s, sample for 5 s → **Pass criteria:** `pwm2` holds `115`, `fan2_input` stabilizes at `~3200–3700 RPM`, `hwmon6/fan2_input` mirrors accurately.
   - Write `echo 0 > "$HWMON/pwm2"`, wait 4 s → coasts cleanly to `0`.
5. **Hardware Boost (`pwm*_enable = 0`) & BIOS Auto Handoff (`pwm*_enable = 2`):**
   - Write `echo 0 > "$HWMON/pwm1_enable"`, wait 2 s → **Pass criteria:** `pwm1`=`255`, `fan1_input` ramps rapidly toward `~6500–7100 RPM`.
   - Write `echo 2 > "$HWMON/pwm1_enable"` and `echo 2 > "$HWMON/pwm2_enable"`, wait 2 s → **Pass criteria:** both fans hand back smoothly to BIOS auto curve.

## Stage 4 — Fail-Safe & Lifecycle Verification
1. **Unload (`rmmod`) Auto-Restore:**
   - Set `pwm1_enable=1`, `pwm1=115`, `pwm2_enable=1`, `pwm2=115`.
   - Run `sudo rmmod asus_m7600_ec`.
   - Reload `sudo insmod ./asus_m7600_ec.ko` and immediately read `pwm1_enable` and `pwm2_enable` → **Pass criteria:** both read `2` (`bit 7 = 1`, `bit 6 = 0`), confirming clean restore on unload.
2. **In-Kernel Critical Thermal Guard Test (Safe — No Real Overheating!):**
   - Verify parameter clamping: `sudo rmmod asus_m7600_ec && sudo insmod ./asus_m7600_ec.ko cpu_crit_c=50` → verify `dmesg` logs clamping to `75` and `temp1_crit` reads `75000`.
   - With `cpu_crit_c=75` and `pwm1_enable=1`, `pwm1=89` (~35%), apply a brief, controlled CPU load until `ECPU` hits `75°C`, then immediately stop the load and verify:
     - `dmesg` logs critical latch warning,
     - `pwm1` jumps to `255` and `pwm1_enable` reads `0`,
     - writing `pwm1` or `pwm1_enable=1` returns `-EBUSY`,
     - once `ECPU <= 70°C` (5°C hysteresis), `dmesg` logs latch release and normal manual control resumes cleanly.
   - Reload with default `cpu_crit_c=95`, `gpu_crit_c=87`.
3. **EC Drift Recovery Test:**
   - Set `pwm1_enable=1`, `pwm1=115`, then press `Fn+F` (or toggle `/sys/devices/platform/asus-nb-wmi/throttle_thermal_policy`) → verify `dmesg` logs drift re-assertion (if EC reset bit 7) and `pwm1` stays `115`.
4. **Suspend / Resume Test (`zzz`):**
   - Put `pwm1_enable=1`, `pwm1=115`. Run `sudo zzz`, wake laptop after ~5–10 s.
   - Check `dmesg` for clean suspend BIOS-auto restore and clean resume behavior (`auto_on_resume=0` re-applies `115`; repeat with `auto_on_resume=1` and verify fans stay in `2` BIOS auto).

## Stage 5 — DKMS & Void Linux Boot Persistence Verification
1. Install via DKMS (`sudo make install-dkms` or `dkms add`/`build`/`install` for `asus-m7600-ec/0.1.0`).
2. Verify `dkms status` shows `asus-m7600-ec/0.1.0, 6.18.67_1, x86_64: installed`.
3. Test `sudo modprobe asus_m7600_ec` (and `sudo modprobe -r asus_m7600_ec`).
4. Install `/etc/modules-load.d/asus-m7600-ec.conf` and verify `modules-load -n` detects `asus_m7600_ec` for boot auto-loading via `/etc/runit/core-services/02-kmods.sh`.
5. Confirm final steady state (`sensors asus_m7600_ec-*`, `dmesg`, NVIDIA `power/runtime_status == suspended`).
