//
//  ACPIBattery.cpp
//  SMCBatteryManager
//
//  Copyright © 2018 usrsse2. All rights reserved.
//

#include "ACPIBattery.hpp"
#include <IOKit/battery/AppleSmartBatteryCommands.h>
#include <Headers/kern_util.hpp>
#include <Headers/kern_compat.hpp>

/* ------------------------------------------------------------------------
 * Huawei MateBook 16 (EC0, PNP0C09): direct EC access.
 *
 * Methods in OpenCore-injected SSDTs (like SSDT-CHLS's CGBT/CSBT) stop working
 * after an S3 wake on this machine, and the firmware's own \GBTT/\SBTT can't
 * be called by absolute path from here (ProbeResult 0xE00002C2). So the charge
 * thresholds and the battery temperature are read and written on the EC
 * directly, through macOS's EC driver (the same path ACPI itself uses).
 *   0xB0  SCRS  charge start threshold %
 *   0xB1  TCRS  charge stop threshold %
 *   0xAA  BTMP  battery temperature, degrees C
 * ---------------------------------------------------------------------- */
#ifndef kIOACPIAddressSpaceIDEmbeddedController
#define kIOACPIAddressSpaceIDEmbeddedController 3
#endif

static constexpr uint8_t HwEcStart = 0xB0;
static constexpr uint8_t HwEcStop  = 0xB1;
static constexpr uint8_t HwEcBatT  = 0xAA;
static constexpr uint8_t HwEcAcpw  = 0x0F;   // ACPW: negotiated charger watts, 0 = none / rejected

_Atomic(uint32_t) hwChargerWatts;

// MateBook: cell voltages (mV) from the EC (0x9E/0xA0/0xA2, 3-cell pack; seen
// in EC dumps, matching Huawei's GBAI cell values). 0 = unknown.
static constexpr uint8_t HwEcCell1 = 0x9E;
_Atomic(uint32_t) hwCellMv[4];

static IOACPIPlatformDevice *hwEc = nullptr;

static IOACPIPlatformDevice *hwFindEC() {
	if (hwEc)
		return hwEc;
	auto match = IOService::nameMatching("PNP0C09");
	if (!match)
		return nullptr;
	auto it = IOService::getMatchingServices(match);
	match->release();
	if (!it)
		return nullptr;
	OSObject *obj;
	while ((obj = it->getNextObject())) {
		auto dev = OSDynamicCast(IOACPIPlatformDevice, obj);
		if (dev) {
			dev->retain();
			hwEc = dev;
			break;
		}
	}
	it->release();
	if (hwEc)
		SYSLOG("chls", "using EC0 directly for charge thresholds and battery temperature");
	return hwEc;
}

static IOReturn hwEcRead(uint8_t offset, uint8_t &value) {
	auto ec = hwFindEC();
	if (!ec)
		return kIOReturnNoDevice;
	UInt64 v = 0;
	IOACPIAddress addr;
	addr.addr64 = offset;
	auto ret = ec->readAddressSpace(&v, kIOACPIAddressSpaceIDEmbeddedController, addr, 8, 0, 0);
	if (ret == kIOReturnSuccess)
		value = static_cast<uint8_t>(v & 0xFF);
	return ret;
}

/* MateBook: battery manufacture date (SBS format) through Huawei's own WMI
 * method GBAI (WME1 with Buffer { 2, 0x0C, 4 }), as PC Manager reads it.
 * Read once; 0 if missing or not a plausible date (then the old fallback runs). */
static uint16_t hwManufactureDate() {
	static bool done = false;
	static uint16_t date = 0;
	if (done)
		return date;
	auto match = IOService::nameMatching("PNP0C14");
	if (!match)
		return 0;
	auto it = IOService::getMatchingServices(match);
	match->release();
	if (!it)
		return 0;
	bool tried = false;
	OSObject *obj;
	while ((obj = it->getNextObject())) {
		auto dev = OSDynamicCast(IOACPIPlatformDevice, obj);
		if (!dev)
			continue;
		OSObject *uid = nullptr;
		bool huawei = false;
		if (dev->evaluateObject("_UID", &uid) == kIOReturnSuccess && uid) {
			auto str = OSDynamicCast(OSString, uid);
			huawei = str && str->isEqualTo("HWMI");
			uid->release();
		}
		if (!huawei)
			continue;
		tried = true;
		uint8_t buf[8] = { 0x02, 0x0C, 0x04, 0, 0, 0, 0, 0 };
		auto a0 = OSNumber::withNumber(0ULL, 32);
		auto a1 = OSNumber::withNumber(0ULL, 32);
		auto a2 = OSData::withBytes(buf, sizeof(buf));
		if (a0 && a1 && a2) {
			OSObject *params[3] = { a0, a1, a2 };
			OSObject *res = nullptr;
			if (dev->evaluateObject("WME1", &res, params, 3) == kIOReturnSuccess && res) {
				auto pkg = OSDynamicCast(OSArray, res);
				auto data = pkg && pkg->getCount() >= 2 ? OSDynamicCast(OSData, pkg->getObject(1)) : nullptr;
				if (data && data->getLength() >= 3) {
					auto b = static_cast<const uint8_t *>(data->getBytesNoCopy());
					uint16_t v = static_cast<uint16_t>(b[1] | (b[2] << 8));
					uint32_t y = 1980 + (v >> 9), m = (v >> 5) & 0x0F, d = v & 0x1F;
					if (b[0] == 0 && y >= 2015 && y <= 2035 && m >= 1 && m <= 12 && d >= 1)
						date = v;
					SYSLOG("acpib", "Huawei GBAI manufacture date raw 0x%04x -> %s", v, date ? "used" : "ignored");
				}
			}
			if (res)
				res->release();
		}
		if (a0) a0->release();
		if (a1) a1->release();
		if (a2) a2->release();
		break;
	}
	it->release();
	if (tried)
		done = true;   // WMI device found: don't ask again; otherwise retry later
	return date;
}

static IOReturn hwEcWrite(uint8_t offset, uint8_t value) {
	auto ec = hwFindEC();
	if (!ec)
		return kIOReturnNoDevice;
	IOACPIAddress addr;
	addr.addr64 = offset;
	return ec->writeAddressSpace(value, kIOACPIAddressSpaceIDEmbeddedController, addr, 8, 0, 0);
}

uint32_t ACPIBattery::getNumberFromArray(OSArray *array, uint32_t index) {
	auto number = OSDynamicCast(OSNumber, array->getObject(index));
	if (number)
		return number->unsigned32BitValue();
	return BatteryInfo::ValueUnknown;
}

void ACPIBattery::getStringFromArray(OSArray *array, uint32_t index, char *dst, uint32_t dstSize) {
	if (dstSize == 0)
		return;

	const char *src = nullptr;
	auto object = array->getObject(index);
	if (object) {
		if (auto data = OSDynamicCast(OSData, object)) {
			src = reinterpret_cast<const char *>(data->getBytesNoCopy());
			dstSize = min(dstSize - 1, data->getLength());
		} else if (auto string = OSDynamicCast(OSString, object)) {
			src = string->getCStringNoCopy();
			dstSize = min(dstSize - 1, string->getLength());
		}
	}

	if (src) {
		lilu_os_strncpy(dst, src, dstSize);
		dst[dstSize] = '\0';
	} else {
		dst[0] = '\0';
	}
}

bool ACPIBattery::getBatteryInfo(BatteryInfo &bi, bool extended) {
	OSObject *object = nullptr;
	if (device->evaluateObject(extended ? AcpiBatteryInformationEx : AcpiBatteryInformation, &object) != kIOReturnSuccess)
		return false;

	OSArray *info = OSDynamicCast(OSArray, object);
	if (!info) {
		object->release();
		return false;
	}

	if (extended) {
		if (getNumberFromArray(info, BIXPowerUnit) == 0)
			bi.state.powerUnitIsWatt = true;
		bi.designCapacity               = getNumberFromArray(info, BIXDesignCapacity);
		bi.state.lastFullChargeCapacity = getNumberFromArray(info, BIXLastFullChargeCapacity);
		bi.technology                   = getNumberFromArray(info, BIXBatteryTechnology);
		bi.state.designVoltage          = getNumberFromArray(info, BIXDesignVoltage);
		bi.state.designCapacityWarning  = getNumberFromArray(info, BIXDesignCapacityOfWarning);
		bi.state.designCapacityLow      = getNumberFromArray(info, BIXDesignCapacityOfLow);
		bi.cycle                        = getNumberFromArray(info, BIXCycleCount);
		getStringFromArray(info, BIXModelNumber, bi.deviceName, BatteryInfo::MaxStringLen);
		getStringFromArray(info, BIXSerialNumber, bi.serial, BatteryInfo::MaxStringLen);
		getStringFromArray(info, BIXBatteryType, bi.batteryType, BatteryInfo::MaxStringLen);
		getStringFromArray(info, BIXOEMInformation, bi.manufacturer, BatteryInfo::MaxStringLen);
	} else {
		if (getNumberFromArray(info, BIFPowerUnit) == 0)
			bi.state.powerUnitIsWatt = true;
		bi.designCapacity               = getNumberFromArray(info, BIFDesignCapacity);
		bi.state.lastFullChargeCapacity = getNumberFromArray(info, BIFLastFullChargeCapacity);
		bi.technology                   = getNumberFromArray(info, BIFBatteryTechnology);
		bi.state.designVoltage          = getNumberFromArray(info, BIFDesignVoltage);
		bi.state.designCapacityWarning  = getNumberFromArray(info, BIFDesignCapacityOfWarning);
		bi.state.designCapacityLow      = getNumberFromArray(info, BIFDesignCapacityOfLow);
		getStringFromArray(info, BIFModelNumber, bi.deviceName, BatteryInfo::MaxStringLen);
		getStringFromArray(info, BIFSerialNumber, bi.serial, BatteryInfo::MaxStringLen);
		getStringFromArray(info, BIFBatteryType, bi.batteryType, BatteryInfo::MaxStringLen);
		getStringFromArray(info, BIFOEMInformation, bi.manufacturer, BatteryInfo::MaxStringLen);
	}

	info->release();

	if (supplementConfig < 0) {
		OSObject *supplement = nullptr;
		uint32_t res;
		supplementConfig = 0;
		if (device->evaluateObject(AcpiBatteryInfoSup, &supplement) != kIOReturnSuccess) {
			DBGLOG("acpib", "supplement info not available");
		} else {
			OSArray *extra = OSDynamicCast(OSArray, supplement);
			if (extra) {
				res = getNumberFromArray(extra, BISConfig);
				if (res != BatteryInfo::ValueUnknown)
					supplementConfig = res;
				if (supplementConfig > 0) {
					if (supplementConfig & (1U << BISManufactureDate)) {
						res = getNumberFromArray(extra, BISManufactureDate);
						if (res < (((2100U - 1980U) & 0x7FU) << 9U)) {
							bi.manufactureDate = res;
						} else {
							SYSLOG("acpib", "invalid supplement info for ManufactureDate (%x)", res);
							supplementConfig &= ~(1U << BISManufactureDate);
						}
					}
					if (supplementConfig & (1U << BISPackLotCode)) {
						res = getNumberFromArray(extra, BISPackLotCode);
						if (res < UINT16_MAX) {
							bi.batteryManufacturerData.PackLotCode = OSSwapHostToBigInt16(res);
						} else {
							SYSLOG("acpib", "invalid supplement info for PackLotCode (%x)", res);
							supplementConfig &= ~(1U << BISPackLotCode);
						}
					}
					if (supplementConfig & (1U << BISPCBLotCode)) {
						res = getNumberFromArray(extra, BISPCBLotCode);
						if (res < UINT16_MAX) {
							bi.batteryManufacturerData.PCBLotCode = OSSwapHostToBigInt16(res);
						} else {
							SYSLOG("acpib", "invalid supplement info for PCBLotCode (%x)", res);
							supplementConfig &= ~(1U << BISPCBLotCode);
						}
					}
					if (supplementConfig & (1U << BISFirmwareVersion)) {
						res = getNumberFromArray(extra, BISFirmwareVersion);
						if (res < UINT16_MAX) {
							bi.batteryManufacturerData.FirmwareVersion = OSSwapHostToBigInt16(res);
						} else {
							SYSLOG("acpib", "invalid supplement info for FirmwareVersion (%x)", res);
							supplementConfig &= ~(1U << BISFirmwareVersion);
						}
					}
					if (supplementConfig & (1U << BISHardwareVersion)) {
						res = getNumberFromArray(extra, BISHardwareVersion);
						if (res < UINT16_MAX) {
							bi.batteryManufacturerData.HardwareVersion = OSSwapHostToBigInt16(res);
						} else {
							SYSLOG("acpib", "invalid supplement info for HardwareVersion (%x)", res);
							supplementConfig &= ~(1U << BISHardwareVersion);
						}
					}
					if (supplementConfig & (1U << BISBatteryVersion)) {
						res = getNumberFromArray(extra, BISBatteryVersion);
						if (res < UINT16_MAX) {
							bi.batteryManufacturerData.BatteryVersion = OSSwapHostToBigInt16(res);
						} else {
							SYSLOG("acpib", "invalid supplement info for BatteryVersion (%x)", res);
							supplementConfig &= ~(1U << BISBatteryVersion);
						}
					}
					if (supplementConfig & (1U << BSSAverageRate))
						averageRateAvailable = true;
					if (!(supplementConfig & (1U << BSSTemperatureSMBusOnly)))
						bi.state.publishTemperatureKey = true;
				}
			}
			supplement->release();
		}
	}
	DBGLOG("acpib", "supplement config %x", supplementConfig);

	// MateBook: the EC has the battery temperature even though ACPI doesn't report it.
	uint8_t ecTemp = 0;
	if (hwEcRead(HwEcBatT, ecTemp) == kIOReturnSuccess && ecTemp > 0 && ecTemp < 100)
		bi.state.publishTemperatureKey = true;

	// MateBook: real manufacture date instead of the 2016-02-29 fallback.
	if (!bi.manufactureDate)
		bi.manufactureDate = hwManufactureDate();

	bi.validateData(id);

	if (!extended) {
		// Assume battery designed for 1000 cycles
		if (bi.designCapacity && bi.state.lastFullChargeCapacity)
			bi.cycle = (bi.designCapacity - bi.state.lastFullChargeCapacity) * 1000 / bi.designCapacity;
		else
			bi.cycle = 0;
	}

	return true;
}

bool ACPIBattery::updateRealTimeStatus(bool quickPoll) {
	OSObject *acpi = nullptr;
	if (device->evaluateObject(AcpiBatteryStatus, &acpi) != kIOReturnSuccess) {
		//CHECKME: unsure why this should be done here, this may be a mistake
		// of the original implementation, in which case no code is to be run.
		IOSimpleLockLock(batteryInfoLock);
		batteryInfo->state.lastRemainingCapacity = batteryInfo->state.remainingCapacity;
		IOSimpleLockUnlock(batteryInfoLock);
		return false;
	}

	auto status = OSDynamicCast(OSArray, acpi);
	if (!status) {
		IOSimpleLockLock(batteryInfoLock);
		batteryInfo->connected = false;
		//CHECKME: unsure why this should be done here, this may be a mistake
		// of the original implementation, in which case no code is to be run.
		batteryInfo->state.lastRemainingCapacity = batteryInfo->state.remainingCapacity;
		IOSimpleLockUnlock(batteryInfoLock);
		SYSLOG("acpib", "error in ACPI data");
		acpi->release();
		return false;
	}

	IOSimpleLockLock(batteryInfoLock);
	auto st = batteryInfo->state;
	IOSimpleLockUnlock(batteryInfoLock);

	if (supplementConfig > 0) {
		OSObject *supplement = nullptr;
		uint32_t res;
		if (device->evaluateObject(AcpiBatteryStatusSup, &supplement) != kIOReturnSuccess) {
			DBGLOG("acpib", "supplement status not available");
		} else {
			OSArray *extra = OSDynamicCast(OSArray, supplement);
			if (extra) {
				if (supplementConfig & (1U << BSSTemperature)) {
					res = getNumberFromArray(extra, BSSTemperature - BISPackSize);
					if (res != 0 && res < UINT16_MAX) {
						st.temperatureDecikelvin = res;
						if (st.publishTemperatureKey)
							st.temperature = ((double) res - 2731) / 10;
					} else {
						SYSLOG("acpib", "invalid supplement info for Temperature (%u)", res);
						supplementConfig &= ~(1U << BSSTemperature);
						st.publishTemperatureKey = false;
					}
				}
				if (supplementConfig & (1U << BSSTimeToFull)) {
					res = getNumberFromArray(extra, BSSTimeToFull - BISPackSize);
					if (res <= UINT16_MAX) {
						st.timeToFullHW = res;
						DBGLOG("acpib", "TimeToFull (%u)", st.timeToFullHW);
					} else {
						SYSLOG("acpib", "invalid supplement info for TimeToFull (%u)", res);
						supplementConfig &= ~(1U << BSSTimeToFull);
					}
				}
				if (supplementConfig & (1U << BSSTimeToEmpty)) {
					res = getNumberFromArray(extra, BSSTimeToEmpty - BISPackSize);
					if (res <= UINT16_MAX) {
						st.averageTimeToEmptyHW = res;
						DBGLOG("acpib", "TimeToEmpty (%u)", st.averageTimeToEmptyHW);
					} else {
						SYSLOG("acpib", "invalid supplement info for TimeToEmpty (%u)", res);
						supplementConfig &= ~(1U << BSSTimeToEmpty);
					}
				}
				if (supplementConfig & (1U << BSSChargeLevel)) {
					res = getNumberFromArray(extra, BSSChargeLevel - BISPackSize);
					if (res <= 100) {
						st.chargeLevel = res;
						DBGLOG("acpib", "ChargeLevel (%u)", st.chargeLevel);
					} else {
						SYSLOG("acpib", "invalid supplement info for ChargeLevel (%u)", res);
						supplementConfig &= ~(1U << BSSChargeLevel);
					}
				}
				if (supplementConfig & (1U << BSSAverageRate)) {
					res = getNumberFromArray(extra, BSSAverageRate - BISPackSize);
					if (res <= UINT16_MAX) {
						st.signedAverageRateHW = (int16_t) res;
						DBGLOG("acpib", "AverageRate (%d)", st.signedAverageRateHW);
					} else {
						SYSLOG("acpib", "invalid supplement info for AverageRate (%d)", res);
						supplementConfig &= ~(1U << BSSAverageRate);
					}
				}
				if (supplementConfig & (1U << BSSChargingCurrent)) {
					res = getNumberFromArray(extra, BSSChargingCurrent - BISPackSize);
					if (res <= UINT16_MAX) {
						st.chargingCurrent = res;
					} else {
						SYSLOG("acpib", "invalid supplement info for ChargingCurrent (%d)", res);
						supplementConfig &= ~(1U << BSSChargingCurrent);
					}
				}
				if (supplementConfig & (1U << BSSChargingVoltage)) {
					res = getNumberFromArray(extra, BSSChargingVoltage - BISPackSize);
					if (res <= UINT16_MAX) {
						st.chargingVoltage = res;
					} else {
						SYSLOG("acpib", "invalid supplement info for ChargingVoltage (%d)", res);
						supplementConfig &= ~(1U << BSSChargingVoltage);
					}
				}
			}
		}
		supplement->release();
	}

	// MateBook: charger watts from the EC, used by the ACID SMC key (AdapterDetails "Watts").
	uint8_t ecWatts = 0;
	// Keep the last non-zero value: while a charger renegotiates (e.g. a second
	// device joins a dual-port charger) the EC briefly reports 0, and ACID would
	// otherwise fall back to the 60 W dummy.
	if (hwEcRead(HwEcAcpw, ecWatts) == kIOReturnSuccess && ecWatts > 0)
		atomic_store_explicit(&hwChargerWatts, ecWatts, memory_order_relaxed);

	// MateBook: real battery temperature from the EC (replaces the 2931 default).
	uint8_t ecTemp = 0;
	if (hwEcRead(HwEcBatT, ecTemp) == kIOReturnSuccess && ecTemp > 0 && ecTemp < 100) {
		st.temperatureDecikelvin = static_cast<uint16_t>(ecTemp * 10 + 2731);
		if (st.publishTemperatureKey)
			st.temperature = ecTemp;
	}

	// MateBook: real cell voltages (AppleSmartBattery CellVoltage).
	for (uint8_t i = 0; i < 3; i++) {
		uint8_t lo = 0, hi = 0;
		if (hwEcRead(HwEcCell1 + 2 * i, lo) == kIOReturnSuccess &&
			hwEcRead(HwEcCell1 + 2 * i + 1, hi) == kIOReturnSuccess) {
			uint32_t mv = lo | (static_cast<uint32_t>(hi) << 8);
			if (mv >= 2500 && mv <= 4600)
				atomic_store_explicit(&hwCellMv[i], mv, memory_order_relaxed);
		}
	}

	st.state = getNumberFromArray(status, BSTState);
	st.presentRate = getNumberFromArray(status, BSTPresentRate);
	st.remainingCapacity = getNumberFromArray(status, BSTRemainingCapacity);
	st.presentVoltage = getNumberFromArray(status, BSTPresentVoltage);
	if (st.powerUnitIsWatt) {
		st.presentRate = st.presentRate * 1000 / st.designVoltage;
		st.remainingCapacity = st.remainingCapacity * 1000 / st.designVoltage;
	}

	// Sometimes this value can be either reported incorrectly or miscalculated
	// and exceed the actual capacity. Simply workaround it by capping the value.
	// REF: https://github.com/acidanthera/bugtracker/issues/565
	if (st.remainingCapacity > st.lastFullChargeCapacity)
		st.remainingCapacity = st.lastFullChargeCapacity;

	// Average rate calculation
	if (supplementConfig & (1U << BSSAverageRate)) {
		st.averageRate = st.signedAverageRateHW < 0 ? -st.signedAverageRateHW : st.signedAverageRateHW;
	} else {
		if (!st.presentRate || (st.presentRate == BatteryInfo::ValueUnknown)) {
			auto delta = (st.remainingCapacity > st.lastRemainingCapacity ?
						  st.remainingCapacity - st.lastRemainingCapacity :
						  st.lastRemainingCapacity - st.remainingCapacity);
			uint32_t interval = quickPoll ? 3600 / (QuickPollInterval / 1000) : 3600 / (NormalPollInterval / 1000);
			st.presentRate = delta * interval;
		}

		if (!st.averageRate) {
			st.averageRate = st.presentRate;
		} else {
			st.averageRate += st.presentRate;
			st.averageRate >>= 1;
		}

		uint32_t highAverageBound = st.presentRate * (100 + AverageBoundPercent) / 100;
		uint32_t lowAverageBound  = st.presentRate * (100 - AverageBoundPercent) / 100;
		if (st.averageRate > highAverageBound)
			st.averageRate = highAverageBound;
		if (st.averageRate < lowAverageBound)
			st.averageRate = lowAverageBound;
	}

	// Remaining capacity
	if (!st.remainingCapacity || st.remainingCapacity == BatteryInfo::ValueUnknown) {
		SYSLOG("acpib", "battery %d has no remaining capacity reported (%u)", id, st.remainingCapacity);
		// Invalid or zero capacity is not allowed and will lead to boot failure, hack 1 here.
		st.remainingCapacity = st.averageTimeToEmpty = st.runTimeToEmpty = 1;
	} else {
		if (supplementConfig & (1U << BSSTimeToEmpty))
			st.averageTimeToEmpty = st.averageTimeToEmptyHW;
		else
			st.averageTimeToEmpty = st.averageRate ? 60 * st.remainingCapacity / st.averageRate : 60 * st.remainingCapacity;
		st.runTimeToEmpty = st.presentRate ? 60 * st.remainingCapacity / st.presentRate : 60 * st.remainingCapacity;
	}

	// Voltage
	if (!st.presentVoltage || st.presentVoltage == BatteryInfo::ValueUnknown)
		st.presentVoltage = st.designVoltage;

	// Check battery state
	bool bogus = false;
	switch (st.state & BSTStateMask) {
		case BSTNotCharging: {
			if (!st.batteryIsFull) {
				DBGLOG("acpib", "battery %d full, need stats update", id);
				st.needUpdate = true;
			} else {
				DBGLOG("acpib", "battery %d full", id);
			}
			st.calculatedACAdapterConnected = true;
			st.batteryIsFull = true;
			st.chargingCurrent = 0;
			st.timeToFull = 0;
			st.signedPresentRate = st.presentRate;
			st.signedAverageRate = st.averageRate;
			break;
		}
		case BSTDischarging: {
			if (st.calculatedACAdapterConnected) {
				DBGLOG("acpib", "battery %d discharging, need stats update", id);
				st.needUpdate = true;
			} else {
				DBGLOG("acpib", "battery %d discharging", id);
			}
			st.calculatedACAdapterConnected = false;
			st.batteryIsFull = false;
			st.chargingCurrent = 0;
			st.timeToFull = 0;
			st.signedPresentRate = -st.presentRate;
			st.signedAverageRate = -st.averageRate;
			break;
		}
		case BSTCharging: {
			DBGLOG("acpib", "battery %d charging", id);
			st.calculatedACAdapterConnected = true;
			st.batteryIsFull = false;
			if (supplementConfig & (1U << BSSTimeToFull)) {
				st.timeToFull = st.timeToFullHW;
			} else {
				int diff = st.remainingCapacity < st.lastFullChargeCapacity ? st.lastFullChargeCapacity - st.remainingCapacity : 0;
				st.timeToFull = 60 * diff;
				if (st.averageRate != 0)
					st.timeToFull /= st.averageRate;
			}
			st.signedPresentRate = st.presentRate;
			st.signedAverageRate = st.averageRate;
			break;
		}
		default: {
			SYSLOG("acpib", "bogus status data from battery %d (%x)", id, st.state);
			st.batteryIsFull = false;
			bogus = true;
			break;
		}
	}

	st.lastRemainingCapacity = st.remainingCapacity;

	// bool warning  = st.remainingCapacity <= st.designCapacityWarning || st.runTimeToEmpty < 10;
	bool critical = st.remainingCapacity <= st.designCapacityLow || st.runTimeToEmpty < 5;
	if (st.state & BSTCritical) {
		DBGLOG("acpib", "battery %d is in critical state", id);
		critical = true;
	}

	// When we report battery failure, AppleSmartBatteryManager sets isCharging=false.
	// So we don't report battery failure when it's charging.
	st.bad = (st.state & BSTStateMask) != BSTCharging && st.lastFullChargeCapacity < 2 * st.designCapacityWarning;
	st.bogus = bogus;
	st.critical = critical;

	acpi->release();

	IOSimpleLockLock(batteryInfoLock);
	batteryInfo->state = st;
	IOSimpleLockUnlock(batteryInfoLock);

	// one more poll when a stats update is needed but already full
	return (st.needUpdate ? false : st.batteryIsFull);
}

bool ACPIBattery::updateStaticStatus(bool *calculatedACAdapterConnection) {
	if (device == nullptr) {
		PANIC("acpib", "checkStatus found device to be null");
		return false;
	}

	UInt32 acpi = 0;
	if (device->evaluateInteger(AcpiStatus, &acpi) == kIOReturnSuccess) {
		DBGLOG("acpib", "return status %x", acpi);

		bool connected = (acpi & 0x10) ? true : false;
		IOSimpleLockLock(batteryInfoLock);
		if (connected == batteryInfo->connected && !batteryInfo->state.needUpdate) {
			// No status change, most likely, just continue
			if (calculatedACAdapterConnection)
				*calculatedACAdapterConnection = batteryInfo->state.calculatedACAdapterConnected;
			IOSimpleLockUnlock(batteryInfoLock);
		} else if (!connected) {
			// Disconnected, reset the state
			*batteryInfo = BatteryInfo{};
			IOSimpleLockUnlock(batteryInfoLock);
			if (calculatedACAdapterConnection)
				*calculatedACAdapterConnection = false;
			DBGLOG("acpib", "battery %d disconnected", id);
		} else {
			// Connected, most expensive
			IOSimpleLockUnlock(batteryInfoLock);
			BatteryInfo bi;
			bi.connected = true;
			if (!getBatteryInfo(bi, true) && !getBatteryInfo(bi, false))
				bi.connected = false;

			if (calculatedACAdapterConnection)
				*calculatedACAdapterConnection = bi.state.calculatedACAdapterConnected;

			IOSimpleLockLock(batteryInfoLock);
			*batteryInfo = bi;
			IOSimpleLockUnlock(batteryInfoLock);

			DBGLOG("acpib", "battery %d connected or updated -> %d", id, bi.connected);
		}

		return connected;
	}

	// Failure to obtain battery status, this is very bad
	IOSimpleLockLock(batteryInfoLock);
	batteryInfo->connected = false;
	batteryInfo->state.calculatedACAdapterConnected = false;
	if (calculatedACAdapterConnection) *calculatedACAdapterConnection = false;
	IOSimpleLockUnlock(batteryInfoLock);
	return false;
}

uint16_t ACPIBattery::calculateBatteryStatus() {
	uint16_t value = 0;
	if (batteryInfo->connected) {
		value = kBInitializedStatusBit;
		auto st = batteryInfo->state.state;
		if (st & BSTDischarging)
			value |= kBDischargingStatusBit;
		if (st & BSTCritical)
			value |= kBFullyDischargedStatusBit;
		if ((st & BSTStateMask) == BSTNotCharging) {
			if (batteryInfo->state.lastFullChargeCapacity > 0 &&
				batteryInfo->state.lastFullChargeCapacity != BatteryInfo::ValueUnknown &&
				batteryInfo->state.lastFullChargeCapacity <= BatteryInfo::ValueMax &&
				batteryInfo->state.remainingCapacity > 0 &&
				batteryInfo->state.remainingCapacity != BatteryInfo::ValueUnknown &&
				batteryInfo->state.remainingCapacity <= BatteryInfo::ValueMax &&
				batteryInfo->state.remainingCapacity * 100U >= batteryInfo->state.lastFullChargeCapacity * 95U)
				value |= kBFullyChargedStatusBit;
			value |= kBTerminateChargeAlarmBit;
		}

		if (batteryInfo->state.bad) {
			value |= kBTerminateChargeAlarmBit;
			value |= kBTerminateDischargeAlarmBit;
		}
	}

	return value;
}

OSData *ACPIBattery::evaluateThresholdMethod(const char *name, const char *fallback, const uint8_t (&arg)[8]) {
	if (!device) {
		lastThresholdResult = lastThresholdFallbackResult = kIOReturnNoDevice;
		return nullptr;
	}

	auto param = OSData::withBytes(arg, sizeof(arg));
	if (!param) {
		lastThresholdResult = lastThresholdFallbackResult = kIOReturnNoMemory;
		return nullptr;
	}

	OSObject *params[] = { param };
	OSObject *result = nullptr;
	auto ret = device->evaluateObject(name, &result, params, 1);
	lastThresholdResult = ret;
	lastThresholdFallbackResult = kIOReturnSuccess;
	bool usedFallback = ret != kIOReturnSuccess;
	if (usedFallback) {
		OSSafeReleaseNULL(result);
		ret = device->evaluateObject(fallback, &result, params, 1);
		lastThresholdFallbackResult = ret;
	}
	param->release();

	auto data = OSDynamicCast(OSData, result);
	if (ret == kIOReturnSuccess && !data) {
		// The method ran but did not return a buffer.
		if (usedFallback)
			lastThresholdFallbackResult = kIOReturnBadMedia;
		else
			lastThresholdResult = kIOReturnBadMedia;
	}
	if (ret != kIOReturnSuccess || !data) {
		DBGLOG("chls", "battery %d threshold method %s/%s failed %X", id, name, fallback, ret);
		OSSafeReleaseNULL(result);
		return nullptr;
	}

	return data;
}

bool ACPIBattery::getChargeThresholds(uint8_t &start, uint8_t &stop) {
	// MateBook: EC first (survives sleep), ACPI methods only if the EC isn't reachable.
	uint8_t s = 0, t = 0;
	IOReturn ecRet = hwEcRead(HwEcStart, s);
	if (ecRet == kIOReturnSuccess)
		ecRet = hwEcRead(HwEcStop, t);
	if (ecRet == kIOReturnSuccess) {
		lastThresholdResult = kIOReturnSuccess;
		lastThresholdFallbackResult = kIOReturnSuccess;
		start = s;
		stop = t;
		return true;
	}

	uint8_t arg[8] {};
	auto data = evaluateThresholdMethod(AcpiGetChargeThresholds, AcpiGetChargeThresholdsSup, arg);
	if (!data)
		return false;

	bool ok = false;
	if (data->getLength() >= 3) {
		auto bytes = static_cast<const uint8_t *>(data->getBytesNoCopy());
		// Byte 0 is the status (0 = success), bytes 1 and 2 are start and stop thresholds.
		if (bytes[0] == 0) {
			start = bytes[1];
			stop = bytes[2];
			ok = true;
		}
	}

	data->release();
	return ok;
}

bool ACPIBattery::setChargeThresholds(uint8_t start, uint8_t stop) {
	// MateBook: EC first. Never write 0/0, which switches the EC to Huawei's smart mode (40/70).
	if (hwFindEC()) {
		if (start == 0 && stop == 0) {
			lastThresholdResult = kIOReturnBadArgument;
			return false;
		}
		// Start first, then stop, like the firmware's SBTT.
		IOReturn ret = hwEcWrite(HwEcStart, start);
		if (ret == kIOReturnSuccess)
			ret = hwEcWrite(HwEcStop, stop);
		lastThresholdResult = ret;
		lastThresholdFallbackResult = kIOReturnSuccess;
		return ret == kIOReturnSuccess;
	}

	// Bytes 0 and 1 are the WMI function ids (unused by the method), bytes 2 and 3 are start and stop.
	uint8_t arg[8] {};
	arg[2] = start;
	arg[3] = stop;
	auto data = evaluateThresholdMethod(AcpiSetChargeThresholds, AcpiSetChargeThresholdsSup, arg);
	if (!data)
		return false;

	bool ok = data->getLength() >= 1 && static_cast<const uint8_t *>(data->getBytesNoCopy())[0] == 0;
	data->release();
	return ok;
}
