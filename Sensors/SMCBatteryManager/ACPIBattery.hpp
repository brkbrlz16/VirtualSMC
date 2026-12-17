//
//  ACPIBattery.hpp
//  SMCBatteryManager
//
//  Copyright © 2018 usrsse2. All rights reserved.
//

#ifndef ACPIBattery_hpp
#define ACPIBattery_hpp

#include <IOKit/IOService.h>
#include <IOKit/IOReportTypes.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/IOTimerEventSource.h>
#include "BatteryManagerState.hpp"
#include <stdatomic.h>

/**
 *  MateBook: charger watts as reported by the EC (0x0F, ACPW), refreshed on the
 *  battery poll (workloop). Read lock-free by the ACID SMC key. 0 = unknown.
 */
extern _Atomic(uint32_t) hwChargerWatts;
extern _Atomic(uint32_t) hwCellMv[4];   // MateBook: cell voltages (mV), 0 = unknown

/**
 *  MateBook (AC-N/AC-W, off with -batnoacn): active charging port from the EC port voltages,
 *  refreshed on the battery poll only when hwPortTracking is on. 0 = none, 1 = lower port
 *  (EC port 1, 0xD0), 2 = upper port (EC port 2, 0xD2). Read lock-free by the AC-W key.
 */
extern _Atomic(uint32_t) hwActivePort;
extern bool hwPortTracking;
static constexpr uint8_t HwChargePortCount = 2;

class ACPIBattery {
public:

	/**
	 * Battery device identifier
	 */
	static constexpr const char *PnpDeviceIdBattery = "PNP0C0A";

	/**
	 *  Peak accuracy for average in percents
	 */
	static constexpr uint8_t AverageBoundPercent = 25;

	/**
	 *  Quick battery info refresh in milliseconds
	 */
	static constexpr uint32_t QuickPollInterval = 1000;

	/**
	 *  Full battery info refresh in milliseconds
	 */
	static constexpr uint32_t NormalPollInterval = 60000;

	/**
	 *  Time to handle ACPI notification in milliseconds
	 */
	static constexpr uint32_t QuickPollPeriod = 60000;

	/**
	 *  Amount of quick polls to do on ACPI notification
	 */
	static constexpr uint32_t QuickPollCount = QuickPollPeriod / QuickPollInterval;

	/**
	 *  Battery status obtained from ACPI _BST
	 */
	enum {
		/**
		 Means that the battery is not charging and not discharging.
		 It may happen when the battery is fully charged,
		 or when AC adapter is connected but charging has not started yet,
		 or when charging is limited to some percent in BIOS settings.
		 */
		BSTNotCharging  = 0,
		BSTDischarging  = 1 << 0,
		BSTCharging     = 1 << 1,
		BSTCritical     = 1 << 2,
		BSTStateMask    = BSTNotCharging | BSTDischarging | BSTCharging,
	};

	/**
	 *  Reference to shared lock for refreshing battery info
	 */
	IOSimpleLock *batteryInfoLock {nullptr};

	/**
	 *  Reference to shared battery info
	 */
	BatteryInfo *batteryInfo {nullptr};

	/**
	 *  Dummy constructor
	 */
	ACPIBattery() {}

	/**
	 *  Actual constructor representing a real device with its own index and shared info struct
	 */
	ACPIBattery(IOACPIPlatformDevice *device, int32_t id, IOSimpleLock *lock, BatteryInfo *info) :
		device(device), id(id), batteryInfoLock(lock), batteryInfo(info) {}

	/**
	 *  Refresh battery static information
	 *  WARNING: updateStaticStatus and updateRealTimeStatus should run sequentially!
	 *
	 *  @param quickPoll  do a quick update
	 *
	 *  @return true when battery is fully charged
	 */
	bool updateRealTimeStatus(bool quickPoll);

	/**
	 *  Refresh battery static information
	 *  WARNING: updateStaticStatus and updateRealTimeStatus should run sequentially!
	 *
	 *  @param calculatedACAdapterConnection  optional ac adapter status if assumed
	 *
	 *  @retun true when battery is connected
	 */
	bool updateStaticStatus(bool *calculatedACAdapterConnection=nullptr);
	
	/**
	 * Calculate value for B0St SMC key and corresponding SMBus command
	 *
	 *  @return value
	 */
	uint16_t calculateBatteryStatus();

	/**
	 *  Read firmware charge thresholds (Huawei-style \\GBTT, or CGBT under the battery device).
	 *
	 *  @param start  charging resumes below this percentage
	 *  @param stop   charging stops at this percentage (0 or 100 means no limit)
	 *
	 *  @return true when the firmware method exists and returned a valid buffer
	 */
	bool getChargeThresholds(uint8_t &start, uint8_t &stop);

	/**
	 *  Write firmware charge thresholds (Huawei-style \\SBTT, or CSBT under the battery device).
	 *  Note: on Huawei firmware start 0 / stop 100 is stored as 0/0, which selects the vendor smart mode.
	 *
	 *  @return true on success
	 */
	bool setChargeThresholds(uint8_t start, uint8_t stop);

	/**
	 *  MateBook: read the charge thresholds from the EC only (no ACPI fallback).
	 *  Used on every battery poll to keep the ChargeLimit status current,
	 *  since HuaweiSMC or Windows can change them without macOS knowing.
	 */
	bool readECThresholds(uint8_t &start, uint8_t &stop);

	/**
	 *  MateBook: read the EC's own state of charge (RSOC, 0x9A), the value its thresholds
	 *  compare against. Diagnostic only.
	 */
	bool readECStateOfCharge(uint8_t &soc);

	/**
	 *  MateBook: the battery counts as fully charged from this percentage up (B0St, CHLC, CHNC).
	 *  Do NOT raise it to 100: the Huawei EC's fixed-100% mode is really 95/100, so it does not
	 *  top up until the battery drops below 95%. With a higher threshold the battery can sit at
	 *  96-99%, powerd never sees "fully charged" and re-arms its 5-minute GaugingMitigationActions
	 *  alarm (DarkWake every 5 minutes on AC). That happened with the old 98% value.
	 *  HuaweiSMC's "Charge to Full Once" uses the same 95% point: change both together.
	 */
	static constexpr uint32_t FullChargePercent = 95;

	/**
	 *  Result codes of the last threshold method evaluation (absolute name, then fallback name).
	 *  Fallback stays kIOReturnSuccess when it was not needed.
	 */
	IOReturn lastThresholdResult {kIOReturnSuccess};
	IOReturn lastThresholdFallbackResult {kIOReturnSuccess};

	/**
	 *  Supplement info config
	 */
	int32_t supplementConfig {-1};

	/**
	 *  QuickPoll will be disable when average rate is available from EC
	 */
	bool averageRateAvailable {false};

private:
	uint32_t getNumberFromArray(OSArray *array, uint32_t index);

	void getStringFromArray(OSArray *array, uint32_t index, char *dst, uint32_t dstSize);

	/**
	 *  Obtain aggregated battery information from ACPI
	 *
	 *  @param bi        battery info to update
	 *  @param extended  read extended info
	 *
	 *  @return true on success
	 */
	bool getBatteryInfo(BatteryInfo &bi, bool extended);

	/**
	 *  Current battery id
	 */
	int32_t id {-1};

	/**
	 *  Current battery ACPI device
	 */
	IOACPIPlatformDevice *device {nullptr};

	/**
	 *  Related ACPI methods
	 */
	static constexpr const char *AcpiStatus               = "_STA";
	static constexpr const char *AcpiBatteryInformation   = "_BIF";
	static constexpr const char *AcpiBatteryInformationEx = "_BIX";
	static constexpr const char *AcpiBatteryStatus        = "_BST";
	static constexpr const char *AcpiBatteryInfoSup       = "CBIS";
	static constexpr const char *AcpiBatteryStatusSup     = "CBSS";
	static constexpr const char *AcpiGetChargeThresholds    = "\\GBTT";
	static constexpr const char *AcpiSetChargeThresholds    = "\\SBTT";
	static constexpr const char *AcpiGetChargeThresholdsSup = "CGBT";
	static constexpr const char *AcpiSetChargeThresholdsSup = "CSBT";

	/**
	 *  Evaluate a firmware charge-threshold method with an 8-byte buffer argument.
	 *  Tries the absolute name first, then the optional method under the battery device.
	 *
	 *  @return returned buffer (retained) or nullptr
	 */
	OSData *evaluateThresholdMethod(const char *name, const char *fallback, const uint8_t (&arg)[8]);

	/**
	 *  Battery Static Information pack layout
	 */
	enum {
		BIFPowerUnit,                    // Integer (DWORD)
		BIFDesignCapacity,               // Integer (DWORD)
		BIFLastFullChargeCapacity,       // Integer (DWORD)
		BIFBatteryTechnology,            // Integer (DWORD)
		BIFDesignVoltage,                // Integer (DWORD)
		BIFDesignCapacityOfWarning,      // Integer (DWORD)
		BIFDesignCapacityOfLow,          // Integer (DWORD)
		BIFBatteryCapacityGranularity1,  // Integer (DWORD)
		BIFBatteryCapacityGranularity2,  // Integer (DWORD)
		BIFModelNumber,                  // String (ASCIIZ)
		BIFSerialNumber,                 // String (ASCIIZ)
		BIFBatteryType,                  // String (ASCIIZ)
		BIFOEMInformation                // String (ASCIIZ)
	};

	/**
	 *  Extended Battery Static Information pack layout
	 */
	enum {
		BIXRevision,                    //Integer
		BIXPowerUnit,
		BIXDesignCapacity,
		BIXLastFullChargeCapacity,      //Integer (DWORD)
		BIXBatteryTechnology,
		BIXDesignVoltage,
		BIXDesignCapacityOfWarning,
		BIXDesignCapacityOfLow,
		BIXCycleCount,                  //Integer (DWORD)
		BIXMeasurementAccuracy,         //Integer (DWORD)
		BIXMaxSamplingTime,             //Integer (DWORD)
		BIXMinSamplingTime,             //Integer (DWORD)
		BIXMaxAveragingInterval,        //Integer (DWORD)
		BIXMinAveragingInterval,        //Integer (DWORD)
		BIXBatteryCapacityGranularity1,
		BIXBatteryCapacityGranularity2,
		BIXModelNumber,
		BIXSerialNumber,
		BIXBatteryType,
		BIXOEMInformation,
	};

	/**
	 *  Battery Real-time Information pack layout
	 */
	enum {
		BSTState,
		BSTPresentRate,
		BSTRemainingCapacity,
		BSTPresentVoltage
	};

	/**
	 *  Maximum size of single supplement pack, minus 1 for the status pack
	 */
	static constexpr uint8_t BISPackSize = 0x10;

	/**
	 *  Battery Information Supplement pack layout
	 */
	enum {
		BISConfig,
		BISManufactureDate,
		BISPackLotCode,
		BISPCBLotCode,
		BISFirmwareVersion,
		BISHardwareVersion,
		BISBatteryVersion
	};

	/**
	 *  Battery Status Supplement pack layout
	 */
	enum {
		BSSTemperature = BISPackSize,
		BSSTimeToFull,
		BSSTimeToEmpty,
		BSSChargeLevel,
		BSSAverageRate,
		BSSChargingCurrent,
		BSSChargingVoltage,
		BSSTemperatureSMBusOnly
	};
};

#endif /* ACPIBattery_hpp */
