//
//  SMCBatteryManager.hpp
//  SMCBatteryManager
//
//  Copyright © 2018 usrsse2. All rights reserved.
//
//  Portions copyright © 2009 Superhai.
//  VoodooBattery. Contact http://www.superhai.com/
//

#ifndef BatteryManagerBase_hpp
#define BatteryManagerBase_hpp

#include "ACPIBattery.hpp"
#include "ACPIACAdapter.hpp"
#include "BatteryManagerState.hpp"
#include <IOKit/IOService.h>
#include <IOKit/IOReportTypes.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/IOTimerEventSource.h>
#include <Headers/kern_util.hpp>
#include <stdatomic.h>

class EXPORT BatteryManager : public OSObject {
	OSDeclareDefaultStructors(BatteryManager)
	
public:
	/**
	 *  Actual battery count
	 */
	uint32_t batteriesCount {0};

	/**
	 *  Actual AC adapter count
	 */
	uint32_t adapterCount {0};

	/**
	 *  Run battery information refresh in quick mode
	 */
	_Atomic(uint32_t) quickPoll;

	/**
	 *  QuickPoll will be disable when all battery has average rate available from EC
	 */
	bool quickPollDisabled {true};

	/**
	 *  State lock, every state access must be guarded by this lock
	 */
	IOSimpleLock *stateLock {nullptr};

	/**
	 *  Main refreshed battery state containing battery information
	 */
	BatteryManagerState state {};

	/**
	 *  Probe battery manager
	 *
	 *  @return true on sucess
	 */
	bool probe();

	/**
	 *  Start battery manager up
	 */
	void start();

	/**
	 *  Firmware charge thresholds are available (CHLS key gets published)
	 */
	bool chargeLimitSupported {false};

	/**
	 *  Queue a macOS charge limit request coming from the CHLS SMC key.
	 *  Safe to call from the SMC access path: the ACPI call runs later on the workloop.
	 *
	 *  @param limit  state of charge limit in percent, 0 or >= 100 means no limit
	 *  @param flags  CHLS flags byte (bit 0 drain, bit 1 no charge to full), logged only
	 */
	void requestChargeLimit(uint8_t limit, uint8_t flags);

	/**
	 *  Publish charge limit diagnostics as the "ChargeLimit" property of the given service
	 *  and keep it updated on every request.
	 */
	void publishChargeLimitStatus(IOService *service);

	/**
	 *  MateBook: tell the subscribed SMBus controller that the power source changed
	 *  (same as an ACPI notification), so macOS re-reads the adapter details.
	 *  Used when the charger's wattage changes while it stays connected.
	 */
	void notifyPowerSourceChanged();

	/**
	 *  Power source interest handler type
	 */
	using PowerSourceInterestHandler = IOReturn (*)(void *target);

	/**
	 *  Subscribe to power source interest changes
	 *  Only one handler could be subscribed to atm.
	 *
	 *  @param h  handler to be called
	 *  @param t  handler target (context)
	 */
	void subscribe(PowerSourceInterestHandler h, void *t);

	/**
	 *  Wake battery manager from sleep or some other power state change
	 */
	void wake();

	/**
	 *  Sleep battery manager
	 */
	void sleep();
	
	/**
	 *  Checks whether any battery is connected, must be guarded by stateLock
	 *
	 *  @return true on success
	 */
	bool batteriesConnected();
	
	/**
	 *  Checks whether any AC adapter is connected, must be guarded by stateLock
	 *
	 *  @return true on success
	 */
	bool adaptersConnected();
	
	/**
	 *  Checks whether the batteries are full, must be guarded by stateLock
	 *
	 *  @return true on success
	 */
	bool batteriesAreFull();

	/**
	 *  Checks whether any adapter is connected, must be guarded by stateLock
	 *
	 *  @return true on success
	 */
	bool externalPowerConnected();

	/**
	 *  Allocate battery manager instance, can only be called once
	 */
	static void createShared();

	/**
	 *  Obtain shared instance for later usage
	 *
	 *  @return battery manager shared instance
	 */
	static BatteryManager *getShared() {
		return instance;
	}
	
	/**
	 *  Calculate battery status in AlarmWarning format
	 *
	 *  @param  index battery index
	 *
	 *  @return calculated value
	 */
	uint16_t calculateBatteryStatus(size_t index);

	/**
	 *  Last access time by SMCSMBusController
	 */
	uint64_t lastAccess {0};

private:
	/**
	 *  The only allowed battery manager instance
	 */
	static BatteryManager *instance;

	/**
	 *  Not publicly exported notifications
	 */
	enum {
		kIOPMSetValue				= 1 << 16,
		kIOPMSetDesktopMode			= 1 << 17,
		kIOPMSetACAdaptorConnected	= 1 << 18
	};

	/**
	 *  Battery information providers
	 */
	ACPIBattery batteries[BatteryManagerState::MaxBatteriesSupported] {};

	/**
	 *  Battery event notifiers
	 */
	IONotifier *batteryNotifiers[BatteryManagerState::MaxBatteriesSupported] {};

	/**
	 *  AC adapter information providers
	 */
	ACPIACAdapter adapters[BatteryManagerState::MaxAcAdaptersSupported] {};

	/**
	 *  Adapter event notifiers
	 */
	IONotifier *adapterNotifiers[BatteryManagerState::MaxAcAdaptersSupported] {};

	/**
	 *  A lock to permit concurrent access
	 */
	IOLock *mainLock {nullptr};

	/**
	 *  Workloop used to poll battery updates on timer basis
	 */
	IOWorkLoop *workloop {nullptr};

	/**
	 *  Workloop timer event sources for refresh scheduling
	 */
	IOTimerEventSource *timerEventSource {nullptr};

	/**
	 *  Workloop event source applying charge limits outside of the SMC access path
	 */
	IOTimerEventSource *chargeLimitEventSource {nullptr};

	/**
	 *  Last requested charge limit, limit | (flags << 8)
	 */
	_Atomic(uint32_t) pendingChargeLimit;

	/**
	 *  Charge threshold state found at startup
	 */
	bool chargeLimitProbed {false};
	bool firmwareLimitAtBoot {false};
	uint8_t bootChargeStart {0};
	uint8_t bootChargeStop {0};

	/**
	 *  macOS has set a limit during this boot, so later "no limit" requests are honoured
	 */
	bool chargeLimitAppliedByMacOS {false};

	/**
	 *  Test mode from the sbatchlstest=N boot argument: applies N once at boot and ignores
	 *  macOS requests for the rest of the boot. N = 100 restores the fixed 100% setting.
	 */
	bool chargeLimitTestActive {false};
	uint32_t chargeLimitTestValue {0};

	/**
	 *  Hysteresis between stop and start thresholds in percent
	 */
	static constexpr uint8_t ChargeLimitHysteresis = 5;

	/**
	 *  Huawei firmware: start/stop 0/0 selects "smart" mode (40-70), so "no limit" is written
	 *  as the fixed 100% setting the vendor tool uses (start 95, stop 100).
	 */
	static constexpr uint8_t NoLimitStart = 95;
	static constexpr uint8_t NoLimitStop  = 100;

	/**
	 *  Diagnostics, guarded by mainLock
	 */
	IOService *chargeLimitStatusService {nullptr};
	const char *chargeLimitStatus {"not probed"};
	IOReturn chargeLimitProbeResult {kIOReturnSuccess};
	IOReturn chargeLimitProbeFallbackResult {kIOReturnSuccess};
	uint32_t chargeLimitRequests {0};
	uint8_t lastRequestLimit {0};
	uint8_t lastRequestFlags {0};
	uint8_t lastWriteStart {0};
	uint8_t lastWriteStop {0};
	bool lastWriteOk {false};
	IOReturn lastWriteResult {kIOReturnSuccess};
	IOReturn lastWriteFallbackResult {kIOReturnSuccess};
	uint8_t firmwareNowStart {0xFF};
	uint8_t firmwareNowStop {0xFF};
	uint8_t ecStateOfCharge {0xFF};
	uint32_t rearmCount {0};
	const char *lastRearmReason {"none"};
	bool lastRearmOk {false};
	uint8_t lastRearmStart {0};
	uint8_t lastRearmStop {0};

	/**
	 *  MateBook: write the thresholds the EC already holds back to it, unchanged.
	 *  After a restart (and possibly sleep) the EC keeps the values in 0xB0/0xB1 but stops
	 *  enforcing them until they are written again. Must be guarded by mainLock.
	 */
	void rearmChargeThresholds(const char *reason);

	/**
	 *  Rebuild the "ChargeLimit" property, must be guarded by mainLock
	 */
	void updateChargeLimitProperty();

	/**
	 *  Detect firmware charge thresholds, must be guarded by mainLock
	 */
	void probeChargeLimit();

	/**
	 *  Apply the pending charge limit through ACPI, runs on the workloop
	 */
	void applyChargeLimit();

	/**
	 *  Initial device check on startup
	 */
	bool initialCheckDevices {false};
    
    /**
     * Previous state to prevent notification spam
     */
    bool prevExternalPowerConnected {false};

	/**
	 *  Handle notification about battery or AC adapter (dis)connection
	 *
	 *  @param messageType      kIOACPIMessageDeviceNotification
	 *  @param provider         The ACPI device being connected or disconnected
	 *  @param messageArgument  nullptr
	 *
	 *  @return kIOReturnSuccess
	 */
	static IOReturn acpiNotification(void *target, void *refCon, UInt32 messageType, IOService *provider, void *messageArgument, vm_size_t argSize);

	/**
	 *  Find available batteries on this system, must be guarded by mainLock
	 *
	 *  @return true on sucess
	 */
	bool findBatteries();

	/**
	 *  Find available ac adapters on this system, must be guarded by mainLock
	 *
	 *  @return true on sucess
	 */
	bool findACAdapters();

	/**
	 *  Check devices for changes, must be guarded by mainLock
	 */
	void checkDevices();

	/**
	 *  Post external power plug-in/plug-out update
	 *
	 *  @param status  true on AC adapter connect
	 */
	void externalPowerNotify(bool status);

	/**
	 *  Decrement quickPoll if positive
	 *
	 *  @return true if decremented
	 */
	bool decrementQuickPoll();

	/**
	 *  Stored subscribed power source change handler target
	 */
	_Atomic(void *) handlerTarget;

	/**
	 *  Stored subscribed power source change handler
	 */
	_Atomic(PowerSourceInterestHandler) handler;
};

#endif /* BatteryManagerBase_hpp */
