/*
 * Built-in iOS battery bring-up service for daisy.
 * Reports 100%, 4200 mV, AC connected, fully charged so SpringBoard,
 * backboardd, and powerd see a healthy IOPMPowerSource.
 */
#if defined(ARM64_BOARD_CONFIG_BCM2837)
#include <IOKit/IOLib.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>

class SweetBattery : public IOPMPowerSource {
	OSDeclareDefaultStructors(SweetBattery);
public:
	bool init(OSDictionary *dictionary = NULL) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(SweetBattery, IOPMPowerSource);

bool
SweetBattery::init(OSDictionary *dictionary)
{
	if (!IOPMPowerSource::init()) {
		return false;
	}
	if (dictionary != NULL) {
		setPropertyTable(dictionary);
	}
	return true;
}

bool
SweetBattery::start(IOService *provider)
{
	if (!IOPMPowerSource::start(provider)) {
		return false;
	}
	setBatteryInstalled(true);
	setExternalConnected(true);
	setExternalChargeCapable(true);
	setIsCharging(false);
	setCurrentCapacity(100);
	setMaxCapacity(100);
	setVoltage(4200);
	setAmperage(0);
	setCycleCount(1);
	setTimeRemaining(0);
	setAdapterInfo(0);
	setLocation(0);
	setProperty("FullyCharged", true);
	setProperty("DesignCapacity", 4000ULL, 32);
	setProperty("InstantAmperage", 0ULL, 32);
	setProperty("Temperature", 2980ULL, 32);
	setProperty("Manufacturer", "Xiaomi");
	setProperty("Model", "BN46");
	setProperty("Serial", "DAISY0001");
	setProperty("AppleRawCurrentCapacity", 4000ULL, 32);
	setProperty("AppleRawMaxCapacity", 4000ULL, 32);
	setProperty("NominalChargeCapacity", 4000ULL, 32);
	setProperty("RawCurrentCapacity", 100ULL, 32);
	setProperty("RawMaxCapacity", 100ULL, 32);
	updateStatus();
	registerService();
	IOLog("SWEET BAT: SweetBattery registered (100%% AC)\n");
	return true;
}

/*
 * Built-in IONetworkController stub for daisy.
 * libMobileGestalt (MGIOKitSupport.c) waits 5 seconds PER CALL for
 * IOServiceMatching("IONetworkController"), which stalls lsd for 15+ minutes
 * during first-boot app indexing when no network controller is registered.
 */
class IONetworkController : public IOService {
	OSDeclareDefaultStructors(IONetworkController);
public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IONetworkController, IOService);

bool
IONetworkController::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	static const uint8_t mac[6] = { 0x02, 0xda, 0x15, 0x00, 0x00, 0x01 };
	setName("wlan");
	setProperty("compatible", "wlan");
	OSData *macData = OSData::withBytes(mac, sizeof(mac));
	if (macData != NULL) {
		setProperty("IOMACAddress", macData);
		setProperty("local-mac-address", macData);
		setProperty("mac-address", macData);
		macData->release();
	}
	setProperty("IOPrimaryInterface", true);
	setProperty("IOBuiltin", true);
	setProperty("BSD Name", "en0");
	registerService();
	IOLog("SWEET NET: IONetworkController stub registered (en0 02:da:15:00:00:01)\n");
	return true;
}

class SweetBluetooth : public IOService {
	OSDeclareDefaultStructors(SweetBluetooth);
public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(SweetBluetooth, IOService);

bool
SweetBluetooth::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setName("bluetooth");
	setProperty("compatible", "bluetooth");
	static const uint8_t bt_mac[6] = { 0x02, 0xda, 0x15, 0x00, 0x00, 0x02 };
	OSData *macData = OSData::withBytes(bt_mac, sizeof(bt_mac));
	if (macData != NULL) {
		setProperty("local-mac-address", macData);
		setProperty("mac-address", macData);
		macData->release();
	}
	registerService();
	IOLog("SWEET BT: bluetooth stub registered (02:da:15:00:00:02)\n");
	return true;
}
#endif /* ARM64_BOARD_CONFIG_BCM2837 */
