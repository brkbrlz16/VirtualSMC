//
//  KeyImplementations.cpp
//  SMCBatteryManager
//
//  Copyright © 2018 usrsse2. All rights reserved.
//

#include "KeyImplementations.hpp"
#include <IOKit/battery/AppleSmartBatteryCommands.h>
#include "SMCBatteryManager.hpp"

SMC_RESULT ACID::readAccess() {
	IOSimpleLockLock(BatteryManager::getShared()->stateLock);
	auto extConnected = BatteryManager::getShared()->externalPowerConnected();
	IOSimpleLockUnlock(BatteryManager::getShared()->stateLock);
	if (extConnected) {
		// Have some dummy value here for now, because ACPI has no means of getting adapter info
		// like power, voltage, serial number through only 2 pins - Vcc and GND.
		data[0] = 0xba;
		data[1] = 0xbe;
		data[2] = 0x3c;
		data[3] = 0x45;
		data[4] = 0xc0;
		data[5] = 0x03;
		data[6] = 0x10;
		data[7] = 0x43;
		// MateBook: real charger watts from the EC. The 8 bytes are one little-endian
		// 64-bit value: family (bits 0-7) 0xBA, serial (8-31), revision (32-35),
		// watts (36-43), adapter ID (44-55). The dummy above decodes to exactly
		// FamilyCode 186, SerialNumber 0x453CBE, Revision 0, Watts 60, AdapterID 256.
		uint32_t watts = atomic_load_explicit(&hwChargerWatts, memory_order_relaxed);
		if (watts > 0 && watts <= 255) {
			data[4] = static_cast<uint8_t>((data[4] & 0x0F) | ((watts & 0x0F) << 4));
			data[5] = static_cast<uint8_t>((data[5] & 0xF0) | ((watts >> 4) & 0x0F));
		}
	} else {
		memset(data, 0, size);
	}
	return SmcSuccess;
}

SMC_RESULT ACIN::readAccess() {
	bool *ptr = reinterpret_cast<bool *>(data);
	IOSimpleLockLock(BatteryManager::getShared()->stateLock);
	*ptr = BatteryManager::getShared()->externalPowerConnected();
	IOSimpleLockUnlock(BatteryManager::getShared()->stateLock);
	return SmcSuccess;
}

SMC_RESULT AC_N::readAccess() {
	// MateBook (AC-N/AC-W, off with -batnoacn): number of USB-C ports that can charge the laptop.
	data[0] = HwChargePortCount;
	return SmcSuccess;
}

SMC_RESULT AC_W::readAccess() {
	// MateBook (AC-N/AC-W, off with -batnoacn): "winner port", the index of the active adapter port.
	// si8 like real Macs: 1 or 2, -1 (0xFF) when no charger. EC order: 1 = lower, 2 = upper.
	IOSimpleLockLock(BatteryManager::getShared()->stateLock);
	auto extConnected = BatteryManager::getShared()->externalPowerConnected();
	IOSimpleLockUnlock(BatteryManager::getShared()->stateLock);
	uint32_t port = atomic_load_explicit(&hwActivePort, memory_order_relaxed);
	data[0] = (extConnected && (port == 1 || port == 2)) ? static_cast<SMC_DATA>(port) : 0xFF;
	return SmcSuccess;
}

SMC_RESULT B0AC::readAccess() {
	int16_t *ptr = reinterpret_cast<int16_t *>(data);
	IOSimpleLockLock(BatteryManager::getShared()->stateLock);
	*ptr = OSSwapHostToBigInt16(BatteryManager::getShared()->state.btInfo[index].state.signedPresentRate);
	IOSimpleLockUnlock(BatteryManager::getShared()->stateLock);
	return SmcSuccess;
}

SMC_RESULT B0AV::readAccess() {
	uint16_t *ptr = reinterpret_cast<uint16_t *>(data);
	IOSimpleLockLock(BatteryManager::getShared()->stateLock);
	*ptr = OSSwapHostToBigInt16(BatteryManager::getShared()->state.btInfo[index].state.presentVoltage);
	IOSimpleLockUnlock(BatteryManager::getShared()->stateLock);
	return SmcSuccess;
}

SMC_RESULT B0BI::readAccess() {
	IOSimpleLockLock(BatteryManager::getShared()->stateLock);
	data[0] = BatteryManager::getShared()->state.btInfo[index].connected;
	IOSimpleLockUnlock(BatteryManager::getShared()->stateLock);
	return SmcSuccess;
}

SMC_RESULT B0CT::readAccess() {
	uint16_t *ptr = reinterpret_cast<uint16_t *>(data);
	IOSimpleLockLock(BatteryManager::getShared()->stateLock);
	*ptr = OSSwapHostToBigInt16(BatteryManager::getShared()->state.btInfo[index].cycle);
	IOSimpleLockUnlock(BatteryManager::getShared()->stateLock);
	return SmcSuccess;
}


SMC_RESULT B0FC::readAccess() {
	uint16_t *ptr = reinterpret_cast<uint16_t *>(data);
	IOSimpleLockLock(BatteryManager::getShared()->stateLock);
	*ptr = OSSwapHostToBigInt16(BatteryManager::getShared()->state.btInfo[index].state.lastFullChargeCapacity);
	IOSimpleLockUnlock(BatteryManager::getShared()->stateLock);
	return SmcSuccess;
}

SMC_RESULT B0PS::readAccess() {
	//TODO: find what is its value when battery is the active power source
	data[0] = data[1] = 0;
	return SmcSuccess;
}

SMC_RESULT B0RM::readAccess() {
	uint16_t *ptr = reinterpret_cast<uint16_t *>(data);
	IOSimpleLockLock(BatteryManager::getShared()->stateLock);
	*ptr = OSSwapHostToBigInt16(BatteryManager::getShared()->state.btInfo[index].state.remainingCapacity);
	IOSimpleLockUnlock(BatteryManager::getShared()->stateLock);
	return SmcSuccess;
}

SMC_RESULT B0St::readAccess() {
	uint16_t *ptr = reinterpret_cast<uint16_t *>(data);
	IOSimpleLockLock(BatteryManager::getShared()->stateLock);
	*ptr = OSSwapHostToBigInt16(BatteryManager::getShared()->calculateBatteryStatus(index));
	IOSimpleLockUnlock(BatteryManager::getShared()->stateLock);
	return SmcSuccess;
}

SMC_RESULT B0TF::readAccess() {
	uint16_t *ptr = reinterpret_cast<uint16_t *>(data);
	IOSimpleLockLock(BatteryManager::getShared()->stateLock);
	auto state = BatteryManager::getShared()->state.btInfo[index].state.state & ACPIBattery::BSTStateMask;
	if (state == ACPIBattery::BSTCharging)
		*ptr = OSSwapHostToBigInt16(BatteryManager::getShared()->state.btInfo[index].state.timeToFull);
	else
		*ptr = 0xffff;
	IOSimpleLockUnlock(BatteryManager::getShared()->stateLock);
	return SmcSuccess;
}

SMC_RESULT BATP::readAccess() {
	bool *ptr = reinterpret_cast<bool *>(data);
	IOSimpleLockLock(BatteryManager::getShared()->stateLock);
	*ptr = BatteryManager::getShared()->externalPowerConnected() == false;
	IOSimpleLockUnlock(BatteryManager::getShared()->stateLock);
	return SmcSuccess;
}

SMC_RESULT BBAD::readAccess() {
	// TODO: what's with multiple batteries?
	bool *ptr = reinterpret_cast<bool *>(data);
	IOSimpleLockLock(BatteryManager::getShared()->stateLock);
	*ptr = BatteryManager::getShared()->state.btInfo[0].state.bad;
	IOSimpleLockUnlock(BatteryManager::getShared()->stateLock);
	return SmcSuccess;
}

SMC_RESULT BBIN::readAccess() {
	bool *ptr = reinterpret_cast<bool *>(data);
	IOSimpleLockLock(BatteryManager::getShared()->stateLock);
	*ptr = BatteryManager::getShared()->batteriesConnected();
	IOSimpleLockUnlock(BatteryManager::getShared()->stateLock);
	return SmcSuccess;
}

SMC_RESULT BFCL::readAccess() {
	//TODO: implement this
	data[0] = 100;
	return SmcSuccess;
}

SMC_RESULT BNum::readAccess() {
	data[0] = BatteryManager::getShared()->batteriesCount;
	return SmcSuccess;
}

SMC_RESULT BSIn::readAccess() {
	enum {
		BSInCharging          = 1,
		BSInACPresent         = 2,
		BSInACPresenceChanged = 4,
		BSInOSStopCharge      = 8,
		BSInOSCalibrationReq  = 16,
		BSInBTQueryInProgress = 32,
		BSInBTOk              = 64,
		BSInAdcInProgress     = 128
	};

	data[0] = BSInBTOk;
	IOSimpleLockLock(BatteryManager::getShared()->stateLock);
	if (BatteryManager::getShared()->externalPowerConnected()) {
		if (!BatteryManager::getShared()->batteriesAreFull())
			data[0] |= BSInCharging;
		data[0] |= BSInACPresent;
	}
	IOSimpleLockUnlock(BatteryManager::getShared()->stateLock);
	return SmcSuccess;
}

SMC_RESULT BRSC::readAccess() {
	// TODO: what's with multiple batteries?
	data[0] = 0;
	IOSimpleLockLock(BatteryManager::getShared()->stateLock);
	if (!BatteryManager::getShared()->batteriesCount ||
		!BatteryManager::getShared()->state.btInfo[0].connected)
		data[1] = 0;
	else if (BatteryManager::getShared()->state.btInfo[0].state.chargeLevel)
		data[1] = BatteryManager::getShared()->state.btInfo[0].state.chargeLevel;
	else if (BatteryManager::getShared()->state.btInfo[0].state.lastFullChargeCapacity > 0 &&
		BatteryManager::getShared()->state.btInfo[0].state.lastFullChargeCapacity != BatteryInfo::ValueUnknown &&
		BatteryManager::getShared()->state.btInfo[0].state.lastFullChargeCapacity <= BatteryInfo::ValueMax)
		data[1] = BatteryManager::getShared()->state.btInfo[0].state.remainingCapacity * 100 / BatteryManager::getShared()->state.btInfo[0].state.lastFullChargeCapacity;
	else
		data[1] = 0;
	IOSimpleLockUnlock(BatteryManager::getShared()->stateLock);
	return SmcSuccess;
}

SMC_RESULT CHBI::readAccess() {
	uint16_t *ptr = reinterpret_cast<uint16_t *>(data);
	IOSimpleLockLock(BatteryManager::getShared()->stateLock);
	*ptr = OSSwapHostToBigInt16(BatteryManager::getShared()->state.btInfo[0].state.chargingCurrent);
	IOSimpleLockUnlock(BatteryManager::getShared()->stateLock);
	return SmcSuccess;
}

SMC_RESULT BCnV::readAccess() {
	// MateBook: macOS builds BatteryData.CellVoltage from the BCnV keys.
	uint32_t mv = index < 4 ? atomic_load_explicit(&hwCellMv[index], memory_order_relaxed) : 0;
	if (!mv)
		mv = defaultBatteryCellVoltage;   // EC not read yet: old behaviour
	*reinterpret_cast<uint16_t *>(data) = OSSwapHostToBigInt16(static_cast<uint16_t>(mv));
	return SmcSuccess;
}

SMC_RESULT CHBV::readAccess() {
	uint16_t *ptr = reinterpret_cast<uint16_t *>(data);
	IOSimpleLockLock(BatteryManager::getShared()->stateLock);
	*ptr = OSSwapHostToBigInt16(BatteryManager::getShared()->state.btInfo[0].state.chargingVoltage);
	IOSimpleLockUnlock(BatteryManager::getShared()->stateLock);
	return SmcSuccess;
}

SMC_RESULT CHLC::readAccess() {
	// TODO: does it have any other values?
	IOSimpleLockLock(BatteryManager::getShared()->stateLock);
	if (BatteryManager::getShared()->batteriesCount > 0 &&
		BatteryManager::getShared()->state.btInfo[0].connected &&
		BatteryManager::getShared()->state.btInfo[0].state.lastFullChargeCapacity > 0 &&
		BatteryManager::getShared()->state.btInfo[0].state.lastFullChargeCapacity != BatteryInfo::ValueUnknown &&
		BatteryManager::getShared()->state.btInfo[0].state.lastFullChargeCapacity <= BatteryInfo::ValueMax &&
		BatteryManager::getShared()->state.btInfo[0].state.remainingCapacity > 0 &&
		BatteryManager::getShared()->state.btInfo[0].state.remainingCapacity != BatteryInfo::ValueUnknown &&
		BatteryManager::getShared()->state.btInfo[0].state.remainingCapacity <= BatteryInfo::ValueMax &&
		BatteryManager::getShared()->state.btInfo[0].state.remainingCapacity * 100 >= BatteryManager::getShared()->state.btInfo[0].state.lastFullChargeCapacity * ACPIBattery::FullChargePercent)
		data[0] = 2;
	else
		data[0] = 1;
	IOSimpleLockUnlock(BatteryManager::getShared()->stateLock);
	return SmcSuccess;
}

SMC_RESULT CHNC::readAccess() {
	// NotChargingReason (ChargerData), verified with powerd on macOS 26 Tahoe:
	//   0 = charging, 128 (bit 7) = no adapter, 4 = AC attached and full (>= FullChargePercent,
	//   powerd then logs "FC detected"), bit 24 + bit 14 = held by a charge limit (powerd: "Charging On Hold").
	//   The menu bar still shows the bolt: charging iconography is not supported on this Mac (macOS fallback).
	enum : uint32_t {
		ReasonNone     = 0,
		ReasonFull     = 4,
		ReasonNoAdapter = 128,
		ReasonLimit    = 1U << 24,
		// powerd's charging state logic shows "Charging On Hold" when bit 14 is set and it owns no hold reason itself.
		ReasonOnHold   = 1U << 14
	};

	uint32_t reason = ReasonNone;
	IOSimpleLockLock(BatteryManager::getShared()->stateLock);
	if (!BatteryManager::getShared()->externalPowerConnected()) {
		reason = ReasonNoAdapter;
	} else if (BatteryManager::getShared()->batteriesCount > 0 &&
			   BatteryManager::getShared()->state.btInfo[0].connected &&
			   (BatteryManager::getShared()->state.btInfo[0].state.state & ACPIBattery::BSTStateMask) == ACPIBattery::BSTNotCharging) {
		auto &st = BatteryManager::getShared()->state.btInfo[0].state;
		bool known = st.lastFullChargeCapacity > 0 &&
			st.lastFullChargeCapacity != BatteryInfo::ValueUnknown &&
			st.lastFullChargeCapacity <= BatteryInfo::ValueMax &&
			st.remainingCapacity > 0 &&
			st.remainingCapacity != BatteryInfo::ValueUnknown &&
			st.remainingCapacity <= BatteryInfo::ValueMax;
		if (known && st.remainingCapacity * 100U >= st.lastFullChargeCapacity * ACPIBattery::FullChargePercent)
			reason = ReasonFull;
		else if (known)
			reason = ReasonLimit | ReasonOnHold;
	} else if (BatteryManager::getShared()->batteriesCount > 0 &&
			   BatteryManager::getShared()->state.btInfo[0].connected &&
			   (BatteryManager::getShared()->state.btInfo[0].state.state & ACPIBattery::BSTStateMask) == ACPIBattery::BSTDischarging) {
		// Adapter connected but the battery discharges: the EC drains down to a charge limit set below the current level.
		reason = ReasonLimit | ReasonOnHold;
	}
	IOSimpleLockUnlock(BatteryManager::getShared()->stateLock);

	uint32_t *ptr = reinterpret_cast<uint32_t *>(data);
	*ptr = OSSwapHostToBigInt32(reason);
	return SmcSuccess;
}

SMC_RESULT CHLS::update(const SMC_DATA *src) {
	// powerd writes 2 bytes: byte 0 = state of charge limit in percent, byte 1 = flags.
	lilu_os_memcpy(data, src, size);
	BatteryManager::getShared()->requestChargeLimit(data[0], size > 1 ? data[1] : 0);
	return SmcSuccess;
}

SMC_RESULT TB0T::readAccess() {
	uint16_t *ptr = reinterpret_cast<uint16_t *>(data);
	IOSimpleLockLock(BatteryManager::getShared()->stateLock);
	*ptr = VirtualSMCAPI::encodeSp(SmcKeyTypeSp78, BatteryManager::getShared()->state.btInfo[index].state.temperature);
	IOSimpleLockUnlock(BatteryManager::getShared()->stateLock);
	return SmcSuccess;
}
