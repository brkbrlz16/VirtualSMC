//
//  SMCBatteryManager.cpp
//  SMCBatteryManager
//
//  Copyright © 2018 usrsse2. All rights reserved.
//

#include <kern/thread_call.h>
#include "BatteryManager.hpp"
#include <Headers/kern_time.hpp>

// MateBook: see notifyPowerSourceChanged() below.
static thread_call_t hwWattsCall = nullptr;
static uint32_t hwLastWatts = 0;

static void hwWattsNotify(thread_call_param_t p0, thread_call_param_t) {
	auto self = static_cast<BatteryManager *>(p0);
	if (self)
		self->notifyPowerSourceChanged();
}

BatteryManager *BatteryManager::instance = nullptr;

OSDefineMetaClassAndStructors(BatteryManager, OSObject)

void BatteryInfo::validateData(int32_t id) {
	if (!state.designVoltage)
		state.designVoltage = DummyVoltage;
	if (state.powerUnitIsWatt) {
		auto mV = state.designVoltage;
		DBGLOG("binfo", "battery %d design voltage %d,%03d", id, mV / 1000, mV % 1000);
		if (designCapacity * 1000 / mV < 900) {
			SYSLOG("binfo", "battery %d reports mWh but uses mAh (%u)", id, designCapacity);
			state.powerUnitIsWatt = false;
		} else {
			designCapacity = designCapacity * 1000 / mV;
			state.lastFullChargeCapacity = state.lastFullChargeCapacity * 1000 / mV;
			state.designCapacityWarning = state.designCapacityWarning * 1000 / mV;
			state.designCapacityLow = state.designCapacityLow * 1000 / mV;
		}
	}

	if (designCapacity < state.lastFullChargeCapacity) {
		SYSLOG("binfo", "battery %d reports lower design capacity than maximum charged (%u/%u)", id,
			   designCapacity, state.lastFullChargeCapacity);
		if (state.lastFullChargeCapacity < ValueMax) {
			auto temp = designCapacity;
			designCapacity = state.lastFullChargeCapacity;
			state.lastFullChargeCapacity = temp;
		}
	}

	DBGLOG("binfo", "battery %d cycle count %u remaining capacity %u", id, cycle, state.lastFullChargeCapacity);
}

void BatteryManager::checkDevices() {
	if (timerEventSource == nullptr) {
		DBGLOG("bmgr", "WTF timerEventSource is null");
		return;
	}
	timerEventSource->cancelTimeout();

	DBGLOG("bmgr", "checkDevices");

	bool batteriesConnected = false;
	bool batteriesConnection[BatteryManagerState::MaxBatteriesSupported] {};
	bool calculatedACAdapterConnection[BatteryManagerState::MaxBatteriesSupported] {};

	for (uint32_t i = 0; i < batteriesCount; i++) {
		batteriesConnected |= batteriesConnection[i] = batteries[i].updateStaticStatus(&calculatedACAdapterConnection[i]);
		quickPollDisabled &= batteries[i].averageRateAvailable;
	}

	bool externalPowerConnected = false;
	for (uint32_t i = 0; i < adapterCount; i++)
		externalPowerConnected |= adapters[i].updateStatus();

	bool batteriesAreFull = false;
	if (batteriesConnected) {
		batteriesAreFull = true;
		for (uint32_t i = 0; i < batteriesCount; i++) {
			if (batteriesConnection[i]) {
				auto poll = atomic_load_explicit(&quickPoll, memory_order_acquire);
				batteriesAreFull = batteriesAreFull && batteries[i].updateRealTimeStatus(poll > 0);
			}
			if (!adapterCount && !externalPowerConnected)
				externalPowerConnected |= calculatedACAdapterConnection[i];
		}
	} else {
		// Safe to assume without batteries you need AC
		externalPowerConnected = true;
	}

	bool powerChanged = !initialCheckDevices || externalPowerConnected != prevExternalPowerConnected;
	if (powerChanged) {
		externalPowerNotify(externalPowerConnected);
		prevExternalPowerConnected = externalPowerConnected;
	}

	// MateBook: re-announce the adapter when its wattage changes while connected.
	uint32_t watts = atomic_load_explicit(&hwChargerWatts, memory_order_relaxed);
	if (externalPowerConnected && watts != hwLastWatts) {
		bool announce = initialCheckDevices && !powerChanged && hwLastWatts != 0;
		hwLastWatts = watts;
		if (announce) {
			if (!hwWattsCall)
				hwWattsCall = thread_call_allocate(hwWattsNotify, this);
			if (hwWattsCall) {
				DBGLOG("bmgr", "charger now %u W, re-announcing power source", watts);
				thread_call_enter(hwWattsCall);
			}
		}
	}
	DBGLOG("bmgr", "status batteriesConnected %d externalPowerConnected %d batteriesAreFull %d", batteriesConnected, externalPowerConnected, batteriesAreFull);

	// MateBook: keep FirmwareStart/FirmwareStop current. Other writers (HuaweiSMC, Windows)
	// change the EC thresholds without going through CHLS. Republish only on a change.
	if (chargeLimitSupported && batteriesCount > 0) {
		uint8_t s = 0, t = 0, soc = 0xFF;
		bool changed = false;
		if (batteries[0].readECThresholds(s, t) && (s != firmwareNowStart || t != firmwareNowStop)) {
			firmwareNowStart = s;
			firmwareNowStop = t;
			changed = true;
		}
		if (batteries[0].readECStateOfCharge(soc) && soc != ecStateOfCharge) {
			ecStateOfCharge = soc;
			changed = true;
		}
		if (changed)
			updateChargeLimitProperty();
	}

	if (decrementQuickPoll()) {
		DBGLOG("bmgr", "quick poll");
		timerEventSource->setTimeoutMS(ACPIBattery::QuickPollInterval);
	} else {
		uint8_t timerDelta = (getCurrentTimeNs() - lastAccess) / (1000000 * ACPIBattery::QuickPollInterval);
		if (timerDelta < 55) {
			DBGLOG("bmgr", "sync normal poll");
			timerEventSource->setTimeoutMS(ACPIBattery::NormalPollInterval - (2 + timerDelta) * ACPIBattery::QuickPollInterval);
		} else {
			DBGLOG("bmgr", "normal poll");
			timerEventSource->setTimeoutMS(ACPIBattery::NormalPollInterval);
		}
	}
}

/* MateBook: Huawei chargers first negotiate standard USB-C power (~94 W) and
 * switch to their 135 W mode a few seconds later; a dual-port charger also
 * changes its wattage when a second device joins. macOS reads the adapter
 * details only when the power source changes, so it could keep a stale value.
 * When the EC wattage changes while the charger stays connected, send the same
 * notification an ACPI power event would, from a separate thread (no locks held). */

void BatteryManager::notifyPowerSourceChanged() {
	if (!quickPollDisabled)
		atomic_store_explicit(&quickPoll, ACPIBattery::QuickPollCount, memory_order_release);
	auto h = atomic_load_explicit(&handler, memory_order_acquire);
	if (h) h(atomic_load_explicit(&handlerTarget, memory_order_acquire));
}

void BatteryManager::externalPowerNotify(bool status) {
	IOPMrootDomain *rd = IOACPIPlatformDevice::getPMRootDomain();
	rd->receivePowerNotification(kIOPMSetACAdaptorConnected | (kIOPMSetValue * status));
}

bool BatteryManager::decrementQuickPoll() {
	do {
		auto poll = atomic_load_explicit(&quickPoll, memory_order_acquire);
		if (poll <= 0)
			return false;

		if (atomic_compare_exchange_strong_explicit(&quickPoll, &poll, poll - 1, memory_order_release, memory_order_relaxed))
			return true;
	} while (1);
}

bool BatteryManager::findBatteries() {
	batteriesCount = 0;
	auto iterator = IORegistryIterator::iterateOver(gIOACPIPlane, kIORegistryIterateRecursively);
	auto pnp = OSString::withCString(ACPIBattery::PnpDeviceIdBattery);
	if (iterator) {
		while (auto entry = iterator->getNextObject()) {
			if (entry->compareName(pnp)) {
				auto device = OSDynamicCast(IOACPIPlatformDevice, entry);
				if (device) {
					DBGLOG("bmgr", "found ACPI PNP battery %s", safeString(entry->getName()));
					batteries[batteriesCount] = ACPIBattery(device, batteriesCount, stateLock, &state.btInfo[batteriesCount]);
					batteryNotifiers[batteriesCount] = device->registerInterest(gIOGeneralInterest, acpiNotification, this);
					if (!batteryNotifiers[batteriesCount]) {
						SYSLOG("bmgr", "battery find is unable to register interest for battery notifications");
						batteriesCount = 0;
						break;
					}

					batteriesCount++;
					if (batteriesCount >= BatteryManagerState::MaxBatteriesSupported)
						break;
				}
			}
		}
		iterator->release();
	} else {
		SYSLOG("bmgr", "battery find failed to iterate over acpi");
	}

	pnp->release();

	return batteriesCount > 0;
}

bool BatteryManager::findACAdapters() {
	adapterCount = 0;
	auto iterator = IORegistryIterator::iterateOver(gIOACPIPlane, kIORegistryIterateRecursively);
	auto pnp = OSString::withCString(ACPIACAdapter::PnpDeviceIdAcAdapter);
	if (iterator) {
		while (auto entry = iterator->getNextObject()) {
			if (entry->compareName(pnp)) {
				auto device = OSDynamicCast(IOACPIPlatformDevice, entry);
				if (device) {
					DBGLOG("bmgr", "found ACPI PNP adapter %s", safeString(entry->getName()));
					adapters[adapterCount] = ACPIACAdapter(device, adapterCount, stateLock, &state.acInfo[adapterCount]);
					adapterNotifiers[adapterCount] = device->registerInterest(gIOGeneralInterest, acpiNotification, this);
					if (!adapterNotifiers[adapterCount]) {
						SYSLOG("bmgr", "adapter find is unable to register interest for adapter notifications");
						adapterCount = 0;
						break;
					}

					adapterCount++;
					if (adapterCount >= BatteryManagerState::MaxAcAdaptersSupported)
						break;
				}
			}
		}
		iterator->release();
	} else {
		SYSLOG("bmgr", "adapter find failed to iterate over acpi");
	}

	pnp->release();

	return adapterCount > 0;
}

void BatteryManager::subscribe(PowerSourceInterestHandler h, void *t) {
	atomic_store_explicit(&handlerTarget, t, memory_order_release);
	atomic_store_explicit(&handler, h, memory_order_release);
}

IOReturn BatteryManager::acpiNotification(void *target, void *refCon, UInt32 messageType, IOService *provider, void *messageArgument, vm_size_t argSize) {
	if (messageType == kIOACPIMessageDeviceNotification) {
		DBGLOG("bmgr", "%s kIOACPIMessageDeviceNotification", safeString(provider->getName()));
		if (target == nullptr) {
			DBGLOG("bmgr", "target is null");
			return kIOReturnError;
		}
		
		auto self = OSDynamicCast(BatteryManager, reinterpret_cast<OSMetaClassBase*>(target));
		if (self == nullptr) {
			DBGLOG("bmgr", "target is not a BatteryManager");
			return kIOReturnError;
		}
		DBGLOG("bmgr", "%s received kIOACPIMessageDeviceNotification", safeString(provider->getName()));
		if (!BatteryManager::getShared()->quickPollDisabled)
			atomic_store_explicit(&self->quickPoll, ACPIBattery::QuickPollCount, memory_order_release);

		IOLockLock(self->mainLock);
		self->checkDevices();
		IOLockUnlock(self->mainLock);

		auto h = atomic_load_explicit(&self->handler, memory_order_acquire);
		if (h) h(atomic_load_explicit(&self->handlerTarget, memory_order_acquire));
	} else {
		DBGLOG("bmgr", "%s received %08X", safeString(provider->getName()), messageType);
	}
	return kIOReturnSuccess;
}

void BatteryManager::wake() {
	IOLockLock(mainLock);
	checkDevices();
	rearmChargeThresholds("wake");
	IOLockUnlock(mainLock);

	auto h = atomic_load_explicit(&handler, memory_order_acquire);
	if (h) h(atomic_load_explicit(&handlerTarget, memory_order_acquire));

	timerEventSource->enable();
}

void BatteryManager::sleep() {
	timerEventSource->disable();
}


bool BatteryManager::probe() {
	bool success = true;

	IOLockLock(mainLock);
	if (!workloop) {
		DBGLOG("bmgr", "probing battery manager");

		// ACPI presence is a requirement, wait for it.
		auto dict = IOService::nameMatching("AppleACPIPlatformExpert");
		if (!dict) {
			SYSLOG("bmgr", "failed to create acpi matching dictionary");
			return false;
		}
		
#if __MAC_OS_X_VERSION_MIN_REQUIRED < __MAC_10_6
		auto acpi = IOService::waitForService(dict);
		if (acpi)
			acpi->retain();
#else
		auto acpi = IOService::waitForMatchingService(dict);
		dict->release();
#endif

		if (!acpi) {
			SYSLOG("bmgr", "failed to wait for acpi");
			return false;
		}

		acpi->release();

		workloop = IOWorkLoop::workLoop();
		timerEventSource = IOTimerEventSource::timerEventSource(this, [](OSObject *object, IOTimerEventSource *sender) {
			auto bm = OSDynamicCast(BatteryManager, object);
			if (bm) {
				IOLockLock(bm->mainLock);
				bm->checkDevices();
				IOLockUnlock(bm->mainLock);
			}
		});
		if (!timerEventSource || !workloop) {
			SYSLOG("bmgr", "failed to create workloop or timer event source");
			success = false;
		}

		if (success && workloop->addEventSource(timerEventSource) != kIOReturnSuccess) {
			SYSLOG("bmgr", "failed to add timer event source");
			success = false;
		}

		// Optional: charge limit support must never block the battery manager from working.
		if (success) {
			chargeLimitEventSource = IOTimerEventSource::timerEventSource(this, [](OSObject *object, IOTimerEventSource *sender) {
				auto bm = OSDynamicCast(BatteryManager, object);
				if (bm)
					bm->applyChargeLimit();
			});
			if (!chargeLimitEventSource || workloop->addEventSource(chargeLimitEventSource) != kIOReturnSuccess) {
				SYSLOG("chls", "failed to create charge limit event source, charge limit disabled");
				OSSafeReleaseNULL(chargeLimitEventSource);
			}
		}
		
		// timerEventSource must exist before adding ACPI notification handler
		if (success && (!findBatteries() || !findACAdapters())) {
			//FIXME: we should work with battery, but without adapter,
			// but we should guarantee that we find adapter if it exists
			SYSLOG("bmgr", "failed to find batteries or adapters!");
			success = false;
		}
		
		DBGLOG("bmgr", "found %u AC adapters and %u batteries", adapterCount, batteriesCount);

		if (!success) {
			OSSafeReleaseNULL(workloop);
			OSSafeReleaseNULL(timerEventSource);
		}
	}
	IOLockUnlock(mainLock);

	return success;
}

void BatteryManager::start() {
	IOLockLock(mainLock);
	if (!initialCheckDevices) {
		checkDevices();
		initialCheckDevices = true;
	}
	if (!chargeLimitProbed) {
		probeChargeLimit();
		chargeLimitProbed = true;
	}
	IOLockUnlock(mainLock);
}

void BatteryManager::probeChargeLimit() {
	if (checkKernelArgument("-sbatnochls")) {
		chargeLimitStatus = "disabled by -sbatnochls";
		SYSLOG("chls", "charge limit support disabled by -sbatnochls");
		return;
	}

	if (batteriesCount == 0) {
		chargeLimitStatus = "no battery found";
		return;
	}

	if (!chargeLimitEventSource) {
		chargeLimitStatus = "no event source";
		return;
	}

	uint8_t start = 0, stop = 0;
	bool found = batteries[0].getChargeThresholds(start, stop);
	chargeLimitProbeResult = batteries[0].lastThresholdResult;
	chargeLimitProbeFallbackResult = batteries[0].lastThresholdFallbackResult;
	if (!found) {
		chargeLimitStatus = "firmware threshold method not usable";
		SYSLOG("chls", "no firmware charge threshold method (\\GBTT or CGBT) found, charge limit not published");
		return;
	}

	bootChargeStart = start;
	bootChargeStop = stop;
	firmwareNowStart = start;
	firmwareNowStop = stop;
	firmwareLimitAtBoot = stop > 0 && stop < 100;
	chargeLimitSupported = true;
	chargeLimitStatus = "supported, waiting for macOS";
	SYSLOG("chls", "firmware charge thresholds found, current start %u stop %u", start, stop);

	uint32_t test = 0;
	if (lilu_get_boot_args("sbatchlstest", &test, sizeof(test)) && test >= 50 && test <= 100) {
		chargeLimitTestActive = true;
		chargeLimitTestValue = test;
		chargeLimitStatus = "test mode, applying sbatchlstest";
		atomic_store_explicit(&pendingChargeLimit, test, memory_order_relaxed);
		chargeLimitEventSource->setTimeoutMS(10);
		SYSLOG("chls", "test mode: applying limit %u from sbatchlstest", test);
		return;
	}

	// Re-arm whatever limit the EC holds from before this boot (Windows, HuaweiSMC or macOS).
	rearmChargeThresholds("boot");
}

void BatteryManager::rearmChargeThresholds(const char *reason) {
	if (!chargeLimitSupported || chargeLimitTestActive || batteriesCount == 0)
		return;

	// EC only: the values are rewritten exactly as read, nothing is decided here.
	uint8_t s = 0, t = 0;
	if (!batteries[0].readECThresholds(s, t)) {
		lastRearmReason = reason;
		lastRearmOk = false;
		updateChargeLimitProperty();
		return;
	}

	firmwareNowStart = s;
	firmwareNowStop = t;
	// Skip 0/0 (smart mode) and anything that doesn't look like a valid start/stop pair.
	if (s == 0 || t > 100 || s >= t) {
		updateChargeLimitProperty();
		DBGLOG("chls", "rearm (%s) skipped, EC thresholds %u/%u", reason, s, t);
		return;
	}

	bool ok = batteries[0].setChargeThresholds(s, t);
	rearmCount++;
	lastRearmReason = reason;
	lastRearmOk = ok;
	lastRearmStart = s;
	lastRearmStop = t;
	updateChargeLimitProperty();
	SYSLOG("chls", "rearm (%s): rewrote EC thresholds %u/%u: %s", reason, s, t, ok ? "ok" : "FAILED");
}

void BatteryManager::requestChargeLimit(uint8_t limit, uint8_t flags) {
	// In test mode the boot argument owns the firmware thresholds for this boot.
	if (chargeLimitTestActive)
		return;
	atomic_store_explicit(&pendingChargeLimit, static_cast<uint32_t>(limit) | (static_cast<uint32_t>(flags) << 8), memory_order_relaxed);
	if (chargeLimitEventSource)
		chargeLimitEventSource->setTimeoutMS(10);
}

void BatteryManager::applyChargeLimit() {
	uint32_t value = atomic_load_explicit(&pendingChargeLimit, memory_order_relaxed);
	uint8_t limit = value & 0xFF;
	uint8_t flags = (value >> 8) & 0xFF;
	bool enable = limit > 0 && limit < 100;

	IOLockLock(mainLock);
	if (!chargeLimitSupported || batteriesCount == 0) {
		IOLockUnlock(mainLock);
		return;
	}

	chargeLimitRequests++;
	lastRequestLimit = limit;
	lastRequestFlags = flags;

	if (!enable && firmwareLimitAtBoot && !chargeLimitAppliedByMacOS && !chargeLimitTestActive) {
		// Do not wipe a limit set from Windows or the firmware just because macOS has none configured.
		chargeLimitStatus = "macOS asked for no limit, kept limit set outside macOS";
		updateChargeLimitProperty();
		IOLockUnlock(mainLock);
		SYSLOG("chls", "macOS requested no limit (flags 0x%02X), keeping limit set outside macOS (start %u stop %u)",
			   flags, bootChargeStart, bootChargeStop);
		return;
	}

	uint8_t start = NoLimitStart, stop = NoLimitStop;
	if (enable) {
		stop = limit;
		// Never produce start 0, which together with a small stop could select the vendor smart mode.
		start = limit > ChargeLimitHysteresis + 1 ? limit - ChargeLimitHysteresis : 1;
	}

	// Skip the write when the firmware already has what we would write,
	// or when no limit is requested and the firmware already charges to 100%.
	uint8_t curStart = 0xFF, curStop = 0xFF;
	if (batteries[0].getChargeThresholds(curStart, curStop)) {
		firmwareNowStart = curStart;
		firmwareNowStop = curStop;
		if ((curStart == start && curStop == stop) || (!enable && curStop == NoLimitStop)) {
			if (chargeLimitTestActive)
				chargeLimitStatus = enable ? "test limit already set" : "test: already at fixed 100%";
			else
				chargeLimitStatus = enable ? "limit already set, nothing written" : "no limit active, nothing written";
			updateChargeLimitProperty();
			IOLockUnlock(mainLock);
			return;
		}
	}

	bool ok = batteries[0].setChargeThresholds(start, stop);
	lastWriteResult = batteries[0].lastThresholdResult;
	lastWriteFallbackResult = batteries[0].lastThresholdFallbackResult;
	uint8_t nowStart = 0xFF, nowStop = 0xFF;
	batteries[0].getChargeThresholds(nowStart, nowStop);
	if (ok && enable)
		chargeLimitAppliedByMacOS = true;
	lastWriteStart = start;
	lastWriteStop = stop;
	lastWriteOk = ok;
	firmwareNowStart = nowStart;
	firmwareNowStop = nowStop;
	if (chargeLimitTestActive)
		chargeLimitStatus = ok ? (enable ? "test limit applied" : "test: fixed 100% restored") : "test write failed";
	else
		chargeLimitStatus = ok ? (enable ? "limit applied" : "limit cleared") : "write failed";
	updateChargeLimitProperty();
	IOLockUnlock(mainLock);

	SYSLOG("chls", "macOS limit %u (flags 0x%02X) -> thresholds start %u stop %u: %s, firmware now reports start %u stop %u",
		   limit, flags, start, stop, ok ? "ok" : "FAILED", nowStart, nowStop);
}

void BatteryManager::publishChargeLimitStatus(IOService *service) {
	IOLockLock(mainLock);
	if (service && !chargeLimitStatusService) {
		service->retain();
		chargeLimitStatusService = service;
	}
	updateChargeLimitProperty();
	IOLockUnlock(mainLock);
}

void BatteryManager::updateChargeLimitProperty() {
	if (!chargeLimitStatusService)
		return;

	auto dict = OSDictionary::withCapacity(24);
	if (!dict)
		return;

	auto setNum = [dict](const char *key, uint64_t value) {
		auto num = OSNumber::withNumber(value, 32);
		if (num) {
			dict->setObject(key, num);
			num->release();
		}
	};

	auto str = OSString::withCString(chargeLimitStatus);
	if (str) {
		dict->setObject("Status", str);
		str->release();
	}
	dict->setObject("Supported", chargeLimitSupported ? kOSBooleanTrue : kOSBooleanFalse);
	setNum("ProbeResult", static_cast<uint32_t>(chargeLimitProbeResult));
	setNum("ProbeFallbackResult", static_cast<uint32_t>(chargeLimitProbeFallbackResult));
	setNum("BootStart", bootChargeStart);
	setNum("BootStop", bootChargeStop);
	setNum("Requests", chargeLimitRequests);
	setNum("LastRequestLimit", lastRequestLimit);
	setNum("LastRequestFlags", lastRequestFlags);
	setNum("LastWriteStart", lastWriteStart);
	setNum("LastWriteStop", lastWriteStop);
	dict->setObject("LastWriteOK", lastWriteOk ? kOSBooleanTrue : kOSBooleanFalse);
	setNum("LastWriteResult", static_cast<uint32_t>(lastWriteResult));
	setNum("LastWriteFallbackResult", static_cast<uint32_t>(lastWriteFallbackResult));
	setNum("FirmwareStart", firmwareNowStart);
	setNum("FirmwareStop", firmwareNowStop);
	setNum("TestLimit", chargeLimitTestValue);
	setNum("ECStateOfCharge", ecStateOfCharge);
	setNum("RearmCount", rearmCount);
	setNum("LastRearmStart", lastRearmStart);
	setNum("LastRearmStop", lastRearmStop);
	dict->setObject("LastRearmOK", lastRearmOk ? kOSBooleanTrue : kOSBooleanFalse);
	auto rr = OSString::withCString(lastRearmReason);
	if (rr) {
		dict->setObject("LastRearmReason", rr);
		rr->release();
	}

	chargeLimitStatusService->setProperty("ChargeLimit", dict);
	dict->release();
}

bool BatteryManager::batteriesConnected() {
	for (uint32_t i = 0; i < batteriesCount; i++)
		if (state.btInfo[i].connected)
			return true;
	return false;
}

bool BatteryManager::adaptersConnected() {
	if (adapterCount) {
		for (uint32_t i = 0; i < adapterCount; i++)
			if (state.acInfo[i].connected)
				return true;
	}
	else {
		for (uint32_t i = 0; i < batteriesCount; i++)
			if (state.btInfo[i].state.calculatedACAdapterConnected)
				return true;
	}
	return false;
}

bool BatteryManager::batteriesAreFull() {
	// I am not fully convinced we should assume that batteries are full when there are none, but so be it.
	for (uint32_t i = 0; i < batteriesCount; i++)
		if (state.btInfo[i].connected && (state.btInfo[i].state.state & ACPIBattery::BSTStateMask) != ACPIBattery::BSTNotCharging)
			return false;
	return true;
}

bool BatteryManager::externalPowerConnected() {
	// Firstly try real adapters
	for (uint32_t i = 0; i < adapterCount; i++)
		if (state.acInfo[i].connected)
			return true;

	// Then try calculated adapters
	bool hasBateries = false;
	for (uint32_t i = 0; i < batteriesCount; i++) {
		if (state.btInfo[i].connected) {
			// Ignore calculatedACAdapterConnected when real adapters exist!
			if (adapterCount == 0 && state.btInfo[i].state.calculatedACAdapterConnected)
				return true;
			hasBateries = true;
		}
	}

	// Safe to assume without batteries you need AC
	return hasBateries == false;
}

uint16_t BatteryManager::calculateBatteryStatus(size_t index) {
	return batteries[index].calculateBatteryStatus();
}

void BatteryManager::createShared() {
	if (instance)
		PANIC("bmgr", "attempted to allocate battery manager again");
	instance = new BatteryManager;
	if (!instance)
		PANIC("bmgr", "failed to allocate battery manager");
	instance->mainLock = IOLockAlloc();
	if (!instance->mainLock)
		PANIC("bmgr", "failed to allocate main battery manager lock");
	instance->stateLock = IOSimpleLockAlloc();
	if (!instance->stateLock)
		PANIC("bmgr", "failed to allocate state battery manager lock");

	atomic_init(&instance->quickPoll, 0);
	atomic_init(&instance->handlerTarget, nullptr);
	atomic_init(&instance->handler, nullptr);
}

