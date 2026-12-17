VirtualSMC – Huawei MateBook 16 battery fork
============================================

> **Unofficial fork** of [acidanthera/VirtualSMC](https://github.com/acidanthera/VirtualSMC).
> Only the **SMCBatteryManager** plugin is modified, for **one laptop**: the
> **Huawei MateBook 16 (AMD Ryzen 7 5800H)** running **macOS 26 Tahoe** with OpenCore.
> For any other machine, use the [official VirtualSMC releases](https://github.com/acidanthera/VirtualSMC/releases).

## ⚠️ Do not use this on other laptops

This SMCBatteryManager reads and **writes** embedded controller (EC) registers directly
(charge thresholds at `0xB0`/`0xB1`, plus temperature, charger and cell voltage registers).
These offsets are specific to this Huawei model's EC. The code does not check the machine
model: on a different laptop the same registers mean something else, and writing to them
can cause unpredictable behaviour. The other plugins are unchanged; VirtualSMC itself only gains an
optional, off-by-default key trace for debugging (see `-vsmckeytrace`).

## What is different from upstream

All changes are in `Sensors/SMCBatteryManager`.

- **No 5-minute DarkWakes on AC.** The battery counts as fully charged from 95%
  (`FullChargePercent`), because the Huawei EC's fixed-100% mode is really 95/100 and does
  not top up above 95%. With a higher threshold, powerd never saw "fully charged" and woke
  the Mac every 5 minutes (`GaugingMitigationActions`). The RTC patch is not needed, so
  Power Nap and DarkWake keep working.
- **Charger status keys powerd expects:** `CHNC` (NotChargingReason: 0 charging,
  128 no adapter, 4 full, bit 24 + bit 14 held by a charge limit) and `CHTC`
  (time thermally limited). Verified against powerd on Tahoe.
- **macOS charge limit (`CHLS`)** mapped to the EC thresholds: a limit L becomes start
  L−5 / stop L, "no limit" becomes 95/100. It never writes 0/0 (that switches the EC to
  Huawei's smart mode, 40/70) and skips writes that change nothing. When macOS asks for
  "no limit" (which powerd also does at every startup) the EC goes back to 95/100, even if a
  limit was set before the restart. To hold a limit regardless of macOS, use HuaweiSMC's
  custom limit, which re-applies its value.
- **Thresholds re-armed at startup and after every wake.** After a restart the EC keeps the
  values in `0xB0`/`0xB1` but stops enforcing them until they are written again (the battery
  then charges past the limit). The kext writes the values the EC already holds back to it,
  unchanged: 2 bytes per boot and per wake, no polling.
- **Direct EC access** through macOS's EC driver, so it keeps working after sleep
  (methods injected by an SSDT stopped working after S3 on this machine). No SSDT is needed.
- **Real values instead of placeholders:** charger wattage (`ACID`, e.g. 135 W, refreshed
  when the charger renegotiates), battery temperature (`TB0T`) and per-cell voltages
  (`BC1V`–`BC3V`, `BatteryData.CellVoltage`).

## Requirements

- [Lilu](https://github.com/acidanthera/Lilu)
- `VirtualSMC.kext` and `SMCBatteryManager.kext` **from the same build** of this repo
- [ECEnabler](https://github.com/1Revenger1/ECEnabler) (the battery fields in this laptop's ACPI are multi-byte)
- Optional: [HuaweiSMC](https://github.com/brkbrlz16/HuaweiSMCGUI) for a custom charge limit
  and battery details in System Settings. When its custom limit is on, it overrides the
  macOS charge limit.

## Boot arguments

- `-vsmckeytrace` – debugging aid in VirtualSMC itself, off by default. Publishes on the VirtualSMC
  service which keys clients asked for: `missing-keys` (don't exist, newest first), `missing-detail`
  (with r/w/i for read/write/key info), `denied-keys` (exist but failed, with the SMC result code),
  `recent-keys` (accessed successfully, with type and size) and the totals. Read it with
  `ioreg -r -c VirtualSMC -l -w0 | grep -E "missing|denied|recent"`.
- `-batnochls` – don't publish `CHLS` (no macOS charge limit support).
- `-batacn` – experimental, off by default: publishes `AC-N` / `AC-W`. `AC-N` = 2 (charging USB-C
  ports), `AC-W` (`si8`) = active port (1 = lower, 2 = upper, -1 = no charger), read from the EC port
  voltages (0xD0/0xD2) on the battery poll. Off by default because on real Macs `AC-N` switches
  macOS to the per-port charger keys (`D1VR`, `D1is`… – real MacBookPro16,x have no `ACID`), which
  this fork doesn't provide, so System Information loses the charger wattage.
- Note: boot-args starting with `-s` never reached the kernel on this machine, so the fork's own
  flags avoid that prefix.
- `sbatchlstest=N` (50–100) – test mode: apply limit N once at boot and ignore macOS
  requests for that boot. `100` restores 95/100. Remove it after testing.

## Checking that it works

```bash
# Charge limit status (FirmwareStart/FirmwareStop are the live EC thresholds)
ioreg -rc SMCBatteryManager -w0 | grep -oE '"(Status|Supported|Requests|LastRequestLimit|FirmwareStart|FirmwareStop|ECStateOfCharge|RearmCount|LastRearmReason|LastRearmOK)"=[^,}]*'

# What macOS sees
ioreg -rn AppleSmartBattery -w0 | grep -E '"(FullyCharged|ExternalConnected|ChargerData)"'

# Gauging wakes while asleep on AC (should not repeat every ~5 minutes)
pmset -g log | grep -E "DarkWake|GaugingMitigation" | tail -20
```

`ECStateOfCharge` is the EC's own percentage (what its thresholds compare against),
`RearmCount` / `LastRearmReason` show the startup and wake re-arms.

Expected: on AC at full, `FullyCharged = Yes` and `NotChargingReason = 4`; on battery, `128`;
held at a limit, `16793600`.

Known and harmless: `kSMCKeyNotFound` for gas-gauge keys (left out on purpose),
`Failed to write to key bvt0`, `UsableBottomOcv`. The menu bar keeps the charging bolt
while held at a limit, because macOS doesn't support charging iconography on this Mac.

## Credits and license

VirtualSMC is made by [vit9696](https://github.com/vit9696) and the
[acidanthera](https://github.com/acidanthera) contributors. See the
[upstream README](https://github.com/acidanthera/VirtualSMC#readme) for documentation of
VirtualSMC and its plugins. This fork is distributed under the same license as upstream;
see [LICENSE.txt](LICENSE.txt).
