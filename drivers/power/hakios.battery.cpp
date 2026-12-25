/*
 * HakiosBattery: the phone's battery as Darwin looks for it, an IOPMPowerSource.
 *
 * powerd finds every service of the class IOPMPowerSource (it calls the first "InternalBattery-0"),
 * listens for its kIOPMMessageBatteryStatusHasChanged and then reads its properties: whether a
 * battery is installed, CurrentCapacity and MaxCapacity (without both it gives up on the battery),
 * whether a charger is connected and charging, voltage, current, cycles, the charger's details.
 * From them it makes the power sources list (IOPSCopyPowerSourcesInfo) and posts its notifications,
 * and everything else follows from that: the status bar's battery, the lock screen's "Charging",
 * the Batteries widget, Settings > Battery.
 *
 * What the values are comes from the audio DSP's battery manager (drivers/audio/hakios.adsp.c,
 * with adsp=1, unless battmgr=0), by way of drivers/power/hakios.battery.c, which calls
 * HakiosBatteryReport() with every reading; the first one makes the service. Nothing here asks
 * the charger anything or tells it anything.
 *
 * As on Apple's newer batteries, CurrentCapacity is the percentage that the fuel gauge shows (and
 * MaxCapacity 100); the charges in mAh are AppleRawCurrentCapacity, AppleRawMaxCapacity (what the
 * gauge has learnt a full charge to be), NominalChargeCapacity and DesignCapacity.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <kern/clock.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/mach_time.h>
#include "hakios_r953_k56_batt_power_vpn.h"
#include "hakios_r956_k61_pwr_hud.h"
#include "hakios_r957_k63_subwatt.h"
extern "C" int hakios_fb_panel_is_dark(void) __attribute__((weak));
extern "C" boolean_t PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_len);

/* The same as struct hakios_battery_state in bsd/sys/hakios.input.h, which is not seen from here. */
struct hakios_battery_state {
	uint32_t size;
	int32_t percent_hundredths;
	int32_t voltage_uv;
	int32_t current_ua;             /* more than 0 while the battery takes charge */
	int32_t temperature_hundredths;
	int32_t present, external, status;
	int32_t charge_uah, full_uah, design_uah, cycles;
	int32_t usb_type;
	int32_t usb_voltage_uv, usb_current_ua;
};

extern "C" void HakiosBatteryReport(const void * state, unsigned size);

/*
 * R956-K61H-v2: Single-instance inheritance chain:
 *   AppleARMPMUCharger : IOPMPowerSource
 *   AppleSmartBattery  : AppleARMPMUCharger
 *   HakiosBattery      : AppleSmartBattery
 * plus compareName() alias matching so ONE IORegistry power source matches
 * IOPMPowerSource (powerd), AppleARMPMUCharger (CTHermes/ChargeLimiter/NiceBarX),
 * AppleSmartBattery (iOS 15-17 HUDs), charger/gas-gauge, and HakiosBattery
 * (inject_sb.c) with zero duplicate battery services.
 */
class AppleARMPMUCharger : public IOPMPowerSource
{
	OSDeclareDefaultStructors(AppleARMPMUCharger);
};

OSDefineMetaClassAndStructors(AppleARMPMUCharger, IOPMPowerSource);

class AppleSmartBattery : public AppleARMPMUCharger
{
	OSDeclareDefaultStructors(AppleSmartBattery);
};

OSDefineMetaClassAndStructors(AppleSmartBattery, AppleARMPMUCharger);

class HakiosBattery : public AppleSmartBattery
{
	OSDeclareDefaultStructors(HakiosBattery);

public:
	virtual bool compareName(OSString * name, OSString ** matched = NULL) const APPLE_KEXT_OVERRIDE;
	void report(const struct hakios_battery_state * b);

private:
	void number(const char * key, long long value);
	void number64(const char * key, int64_t value);
	void liveNumber64(const char * key, int64_t value);
	void liveNumber32(const char * key, long long value);
	void flag(const char * key, bool value);
	void object(const char * key, OSObject * value);
	void publishK61PowerTelemetry(unsigned volt_mv, int32_t amp_ma,
	    const struct hakios_battery_state * b, bool external);
	void publishK61BatteryData(int percent, unsigned volt_mv, int32_t amp_ma,
	    const struct hakios_battery_state * b, int rem, bool external, bool charging);
};

OSDefineMetaClassAndStructors(HakiosBattery, AppleSmartBattery);

static HakiosBattery * battery;
static volatile bool k56_post_register_push = false;
static uint32_t k61_hud_en = 2u;

static inline bool HAKIOS_K61_NOFP
k61_hud_enabled(void)
{
	if (k61_hud_en == 2u) {
		k61_hud_en = 1u;
		(void)PE_parse_boot_argn("battmgr_k61_hud", &k61_hud_en, (int)sizeof(k61_hud_en));
	}
	return k61_hud_en != 0u;
}

bool HAKIOS_K61_NOFP
HakiosBattery::compareName(OSString * name, OSString ** matched) const
{
	if (AppleSmartBattery::compareName(name, matched)) {
		return true;
	}
	if (!k61_hud_enabled() || name == NULL) {
		return false;
	}
	if (hakios_k61_match_battery_service_name(name->getCStringNoCopy())) {
		if (matched != NULL) {
			name->retain();
			*matched = name;
		}
		return true;
	}
	return false;
}

void
HakiosBattery::number(const char * key, long long value)
{
	const OSSymbol * symbol = OSSymbol::withCString(key);
	OSNumber * n = OSNumber::withNumber((unsigned long long) value, 32);

	if (symbol != NULL && n != NULL) {
		setPSProperty(symbol, n);
	}
	OSSafeReleaseNULL(n);
	OSSafeReleaseNULL(symbol);
}

void HAKIOS_K61_NOFP
HakiosBattery::number64(const char * key, int64_t value)
{
	const OSSymbol * symbol = OSSymbol::withCString(key);
	OSNumber * n = OSNumber::withNumber((uint64_t) value, 64);

	if (symbol != NULL && n != NULL) {
		setPSProperty(symbol, n);
	}
	OSSafeReleaseNULL(n);
	OSSafeReleaseNULL(symbol);
}

void HAKIOS_K61_NOFP
HakiosBattery::liveNumber64(const char * key, int64_t value)
{
	OSNumber * n = OSNumber::withNumber((uint64_t) value, 64);
	if (n != NULL) {
		setProperty(key, n);
		n->release();
	}
}

void HAKIOS_K61_NOFP
HakiosBattery::liveNumber32(const char * key, long long value)
{
	OSNumber * n = OSNumber::withNumber((unsigned long long) value, 32);
	if (n != NULL) {
		setProperty(key, n);
		n->release();
	}
}

void HAKIOS_K61_NOFP
HakiosBattery::publishK61PowerTelemetry(unsigned volt_mv, int32_t amp_ma,
    const struct hakios_battery_state * b, bool external)
{
	hakios_k61_power_telemetry_t pt;
	hakios_k61_calc_power_telemetry(amp_ma, (uint32_t) volt_mv, external,
	    b->usb_voltage_uv, b->usb_current_ua, &pt);
	OSDictionary * ptd = OSDictionary::withCapacity(6);
	OSNumber * n = NULL;
	if (ptd != NULL) {
		if ((n = OSNumber::withNumber((unsigned long long) pt.system_current_in_ma, 32)) != NULL) {
			ptd->setObject("SystemCurrentIn", n);
			n->release();
		}
		if ((n = OSNumber::withNumber((unsigned long long) pt.system_voltage_in_mv, 32)) != NULL) {
			ptd->setObject("SystemVoltageIn", n);
			n->release();
		}
		if ((n = OSNumber::withNumber((unsigned long long) pt.system_power_in_mw, 32)) != NULL) {
			ptd->setObject("SystemPowerIn", n);
			n->release();
		}
		if ((n = OSNumber::withNumber((uint64_t) pt.battery_power_mw, 64)) != NULL) {
			ptd->setObject("BatteryPower", n);
			n->release();
		}
		if ((n = OSNumber::withNumber((unsigned long long) pt.system_load_mw, 32)) != NULL) {
			ptd->setObject("SystemLoad", n);
			n->release();
		}
		if ((n = OSNumber::withNumber(0ULL, 32)) != NULL) {
			ptd->setObject("AdapterEfficiencyLoss", n);
			n->release();
		}
		object("PowerTelemetryData", ptd);
		setProperty("PowerTelemetryData", ptd);
		ptd->release();
	}
}

void HAKIOS_K61_NOFP
HakiosBattery::publishK61BatteryData(int percent, unsigned volt_mv, int32_t amp_ma,
    const struct hakios_battery_state * b, int rem, bool external, bool charging)
{
	OSDictionary * bd = OSDictionary::withCapacity(12);
	OSNumber * n = NULL;
	if (bd != NULL) {
		uint64_t amp64 = hakios_k61_signed_osnumber64_bits(amp_ma);
		if ((n = OSNumber::withNumber(amp64, 64)) != NULL) {
			bd->setObject("InstantAmperage", n);
			bd->setObject("Amperage", n);
			bd->setObject("AverageCurrent", n);
			n->release();
		}
		if ((n = OSNumber::withNumber((unsigned long long) volt_mv, 32)) != NULL) {
			bd->setObject("Voltage", n);
			OSArray * cells = OSArray::withCapacity(1);
			if (cells != NULL) {
				cells->setObject(n);
				bd->setObject("CellVoltage", cells);
				cells->release();
			}
			n->release();
		}
		if ((n = OSNumber::withNumber((unsigned long long) percent, 32)) != NULL) {
			bd->setObject("StateOfCharge", n);
			n->release();
		}
		if (b->cycles > 0 && (n = OSNumber::withNumber((unsigned long long) b->cycles, 32)) != NULL) {
			bd->setObject("CycleCount", n);
			n->release();
		}
		if (b->design_uah > 0 && (n = OSNumber::withNumber((unsigned long long) (b->design_uah / 1000), 32)) != NULL) {
			bd->setObject("DesignCapacity", n);
			n->release();
		}
		if (b->full_uah > 0 && (n = OSNumber::withNumber((unsigned long long) (b->full_uah / 1000), 32)) != NULL) {
			bd->setObject("NominalChargeCapacity", n);
			n->release();
		}
		if (b->charge_uah > 0 && (n = OSNumber::withNumber((unsigned long long) (b->charge_uah / 1000), 32)) != NULL) {
			bd->setObject("RawCurrentCapacity", n);
			n->release();
		}
		object("BatteryData", bd);
		setProperty("BatteryData", bd);
		bd->release();
	}
	publishK61PowerTelemetry(volt_mv, amp_ma, b, external);
	clock_sec_t cal_s = 0;
	clock_usec_t cal_us = 0;
	clock_get_calendar_microtime(&cal_s, &cal_us);
	number64("UpdateTime", (int64_t) cal_s);
	int avg_empty = (amp_ma < -1) ? rem : 65535;
	int avg_full = (external && charging && amp_ma > 1) ? rem : 65535;
	number("AvgTimeToEmpty", avg_empty);
	number("InstantTimeToEmpty", avg_empty);
	number("AvgTimeToFull", avg_full);
	number("AppleRawBatteryVoltage", (long long) volt_mv);
	number("BootVoltage", (long long) volt_mv);
	number("VirtualTemperature", b->temperature_hundredths);
	if (b->charge_uah > 0) {
		long long cur_mah = b->charge_uah / 1000;
		number("RawCurrentCapacity", cur_mah);
		number("AppleRawCurrentCapacity", cur_mah);
		liveNumber32("RawCurrentCapacity", cur_mah);
		liveNumber32("AppleRawCurrentCapacity", cur_mah);
	}
	if (b->full_uah > 0) {
		long long full_mah = b->full_uah / 1000;
		number("AppleRawMaxCapacity", full_mah);
		number("NominalChargeCapacity", full_mah);
		liveNumber32("AppleRawMaxCapacity", full_mah);
		liveNumber32("NominalChargeCapacity", full_mah);
	}
	/* Silent direct IORegistry live sync: fresh 3s HUD readings without messageClients storm */
	setProperty("ExternalConnected", external ? kOSBooleanTrue : kOSBooleanFalse);
	setProperty("ExternalChargeCapable", external ? kOSBooleanTrue : kOSBooleanFalse);
	setProperty("IsCharging", charging ? kOSBooleanTrue : kOSBooleanFalse);
	setProperty("FullyCharged", (external && (b->status == 4 || percent == 100)) ? kOSBooleanTrue : kOSBooleanFalse);
	setProperty("PredictiveChargingInhibit", kOSBooleanFalse);
	liveNumber64("Amperage", (int64_t) amp_ma);
	liveNumber64("InstantAmperage", (int64_t) amp_ma);
	liveNumber32("Voltage", (long long) volt_mv);
	liveNumber32("AppleRawBatteryVoltage", (long long) volt_mv);
	liveNumber32("BootVoltage", (long long) volt_mv);
	liveNumber32("Temperature", b->temperature_hundredths);
	liveNumber32("VirtualTemperature", b->temperature_hundredths);
	liveNumber64("UpdateTime", (int64_t) cal_s);
	liveNumber32("AvgTimeToEmpty", avg_empty);
	liveNumber32("InstantTimeToEmpty", avg_empty);
	liveNumber32("AvgTimeToFull", avg_full);
}

void
HakiosBattery::flag(const char * key, bool value)
{
	const OSSymbol * symbol = OSSymbol::withCString(key);

	if (symbol != NULL) {
		setPSProperty(symbol, value ? kOSBooleanTrue : kOSBooleanFalse);
	}
	OSSafeReleaseNULL(symbol);
}

void
HakiosBattery::object(const char * key, OSObject * value)
{
	const OSSymbol * symbol = OSSymbol::withCString(key);

	if (symbol != NULL && value != NULL) {
		setPSProperty(symbol, value);
	}
	OSSafeReleaseNULL(symbol);
}

/*
 * What Darwin calls the charger by (IOPSKeysPrivate.h's kIOPSFamilyCode*, iokit_family_err(sub_iokit_usb, n)),
 * from Linux's POWER_SUPPLY_USB_TYPE_*, as the DSP gives it.
 */
static unsigned
family_code(int usb_type)
{
	switch (usb_type) {
	case 1: return 0xe0004000;      /* SDP, a computer's port: kIOPSFamilyCodeUSBHost */
	case 2: return 0xe0004004;      /* DCP, a charger: kIOPSFamilyCodeUSBChargingPortDedicated */
	case 3: return 0xe0004005;      /* CDP, a computer's charging port: kIOPSFamilyCodeUSBChargingPortDownstream */
	case 5: return 0xe0004009;      /* USB-C: kIOPSFamilyCodeUSBCTypeC */
	case 6: case 7: case 8: return 0xe000400a;      /* USB Power Delivery: kIOPSFamilyCodeUSBCPD */
	default: return 0xe0004007;     /* kIOPSFamilyCodeUSBUnknown */
	}
}

void
HakiosBattery::report(const struct hakios_battery_state * b)
{
	/* (rounded in 64 bits: the DSP's value near INT32_MAX plus 50 would overflow an int) */
	int percent = (int) (((int64_t) b->percent_hundredths + 50) / 100);
	const bool hud_on = k61_hud_enabled();
	percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
	bool installed = b->present != 0;
	bool external = b->external != 0;
	bool fully_charged = external && (b->status == 4 || percent == 100);
	unsigned volt_mv = b->voltage_uv > 0 ? (unsigned) (b->voltage_uv / 1000) : 0u;
	int32_t amp_ma = hud_on
	    ? hakios_k61_normalize_fuxi_amperage_ma(b->current_ua)
	    : hakios_k56_normalize_amperage_ma(b->current_ua, b->status, external);
	/* K61H-v3: Physically consistent IsCharging (false on net-discharge weak USB-SDP or 100% full) */
	bool charging = hud_on
	    ? hakios_k61_effective_is_charging(external, b->status, amp_ma, fully_charged)
	    : (b->external && b->status == 1);
	setBatteryInstalled(installed);
	setExternalConnected(external);
	setExternalChargeCapable(external);
	setIsCharging(charging);
	flag("FullyCharged", fully_charged);    /* POWER_SUPPLY_STATUS_FULL */
	flag("AppleRawExternalConnected", external);
	if (hud_on) {
		flag("PredictiveChargingInhibit", false);
	}
	setCurrentCapacity((unsigned) percent);
	setMaxCapacity(100);
	setVoltage(volt_mv);
	setAmperage(amp_ma);
	if (hud_on) {
		number64("Amperage", amp_ma);
		number64("InstantAmperage", amp_ma);
	} else {
		number("Amperage", amp_ma);
		number("InstantAmperage", amp_ma);
	}
	number("Temperature", b->temperature_hundredths);
	if (b->charge_uah > 0) {
		number("AppleRawCurrentCapacity", b->charge_uah / 1000);
	}
	if (b->full_uah > 0) {
		number("AppleRawMaxCapacity", b->full_uah / 1000);
		number("NominalChargeCapacity", b->full_uah / 1000);
	}
	if (b->design_uah > 0) {
		number("DesignCapacity", b->design_uah / 1000);
	}
	if (b->cycles > 0) {
		setCycleCount((unsigned) b->cycles);
	}
	{
		int rem = hud_on
		    ? (int) hakios_k61_time_remaining_min(b->charge_uah, b->full_uah, amp_ma, external, charging)
		    : (int) hakios_k56_time_remaining_min(b->charge_uah, b->full_uah, amp_ma, external, charging);
		setTimeRemaining(rem);
		if (hud_on) {
			publishK61BatteryData(percent, volt_mv, amp_ma, b, rem, external, charging);
		}
	}

	if (b->external) {
		OSDictionary * adapter = OSDictionary::withCapacity(8);
		long long mv = b->usb_voltage_uv > 0 ? (long long) (b->usb_voltage_uv / 1000) : 0LL;
		long long ma = b->usb_current_ua > 0 ? (long long) (b->usb_current_ua / 1000) : 0LL;
		OSNumber * n;

		if (adapter != NULL) {
			if ((n = OSNumber::withNumber((unsigned long long) ((mv * ma + 500000) / 1000000), 32)) != NULL) {
				adapter->setObject(kIOPMPSAdapterDetailsWattsKey, n);
				n->release();
			}
			if ((n = OSNumber::withNumber((unsigned long long) ma, 32)) != NULL) {
				adapter->setObject(kIOPMPSAdapterDetailsAmperageKey, n);
				n->release();
			}
			if ((n = OSNumber::withNumber((unsigned long long) mv, 32)) != NULL) {
				adapter->setObject(kIOPMPSAdapterDetailsVoltage, n);
				adapter->setObject("Voltage", n);
				n->release();
			}
			if ((n = OSNumber::withNumber((unsigned long long) family_code(b->usb_type), 32)) != NULL) {
				adapter->setObject(kIOPMPSAdapterDetailsFamilyKey, n);
				n->release();
			}
			adapter->setObject("IsWireless", kOSBooleanFalse);
			OSString * desc = OSString::withCString(hakios_k61_adapter_desc(b->usb_type));
			if (desc != NULL) {
				adapter->setObject(kIOPMPSAdapterDetailsDescriptionKey, desc);
				desc->release();
			}
			object(kIOPMPSAdapterDetailsKey, adapter);
			if (hud_on) {
				setProperty(kIOPMPSAdapterDetailsKey, adapter);
			}
			adapter->release();
		}
	} else {
		OSDictionary * none = OSDictionary::withCapacity(6);
		OSNumber * n = OSNumber::withNumber(0ULL, 32);    /* kIOPSFamilyCodeDisconnected */

		if (none != NULL && n != NULL) {
			none->setObject(kIOPMPSAdapterDetailsFamilyKey, n);
			none->setObject(kIOPMPSAdapterDetailsWattsKey, n);
			none->setObject(kIOPMPSAdapterDetailsAmperageKey, n);
			none->setObject(kIOPMPSAdapterDetailsVoltage, n);
			none->setObject("Voltage", n);
			none->setObject("IsWireless", kOSBooleanFalse);
			object(kIOPMPSAdapterDetailsKey, none);
			if (hud_on) {
				setProperty(kIOPMPSAdapterDetailsKey, none);
			}
		}
		OSSafeReleaseNULL(n);
		OSSafeReleaseNULL(none);
	}
	/*
	 * 节流 IOPMPowerSource::updateStatus() 全系统广播：
	 * 仅在首次注册、电量整数 %/外接电源/充电/满电/在位状态变化，或距上次广播 >= 30s 时通知 powerd/SpringBoard，
	 * 彻底根除 r389 每 2.1s 无条件广播 kIOPMMessageBatteryStatusHasChanged 导致 57ms 冻屏吞 7 帧与周期唤醒发热。
	 */
	{
		static uint32_t k56_en = 2u;
		static bool has_notified;
		static int last_percent = -1;
		static bool last_installed, last_external, last_charging, last_fully_charged;
		static int last_volt_mv = -1, last_amp_ma = 0, last_temp = 0, last_charge_uah = -1;
		static uint64_t last_notify_at;

		if (k56_en == 2u) {
			k56_en = 1u;
			(void)PE_parse_boot_argn("battmgr_k56", &k56_en, (int)sizeof(k56_en));
		}
		uint64_t now = mach_absolute_time();
		uint64_t elapsed_ns = 0;
		if (has_notified && now > last_notify_at) {
			absolutetime_to_nanoseconds(now - last_notify_at, &elapsed_ns);
		}
		uint64_t elapsed_ms = elapsed_ns / NSEC_PER_MSEC;
		bool state_changed = !has_notified ||
		    percent != last_percent ||
		    installed != last_installed ||
		    external != last_external ||
		    charging != last_charging ||
		    fully_charged != last_fully_charged;
		bool telem_changed = ((int)volt_mv != last_volt_mv) ||
		    (amp_ma != last_amp_ma) ||
		    (b->temperature_hundredths != last_temp) ||
		    (b->charge_uah != last_charge_uah);
		static uint32_t k63_dark_quiet = 2u;
		if (k63_dark_quiet == 2u) {
			k63_dark_quiet = 1u;
			(void)PE_parse_boot_argn("battmgr_k63_dark_quiet", &k63_dark_quiet, (int)sizeof(k63_dark_quiet));
		}
		bool k63_dark = (hakios_fb_panel_is_dark != NULL) && (hakios_fb_panel_is_dark() != 0);
		bool force_reg = k56_post_register_push;
		if (hakios_k63_iopm_should_push(k63_dark_quiet != 0u, k56_en != 0u, k63_dark,
		    state_changed, telem_changed, force_reg, elapsed_ms)) {
			updateStatus();
			k56_post_register_push = false;
			has_notified = true;
			last_percent = percent;
			last_installed = installed;
			last_external = external;
			last_charging = charging;
			last_fully_charged = fully_charged;
			last_volt_mv = (int)volt_mv;
			last_amp_ma = amp_ma;
			last_temp = b->temperature_hundredths;
			last_charge_uah = b->charge_uah;
			last_notify_at = now;
			if (battery != NULL) {
				IOLog("adsp: battmgr: IOPMPowerSource updateStatus pushed cap=%d ext=%d chg=%d v=%u ma=%d t=%d\n",
				    percent, external ? 1 : 0, charging ? 1 : 0, volt_mv, (int)amp_ma, (int)b->temperature_hundredths);
			}
		}
	}
	{
		static int prev_external = -1;
		int ext_now = external ? 1 : 0;

		if (prev_external != -1 && prev_external != ext_now) {
			IOLog("HakiosBattery: external %d -> %d (status=%d charging=%d percent=%d)\n",
			    prev_external, ext_now, b->status, charging ? 1 : 0, percent);
		}
		prev_external = ext_now;
	}
}

/* With every reading of the battery (drivers/power/hakios.battery.c); the first one makes the service. One caller at a time. */
void
HakiosBatteryReport(const void * state, unsigned size)
{
	const struct hakios_battery_state * b = (const struct hakios_battery_state *) state;
	IOService * platform;

	if (size != sizeof(struct hakios_battery_state) || b->size != sizeof(struct hakios_battery_state)) {
		static bool said;

		if (!said) {
			said = true;
			IOLog("HakiosBattery: the battery's state is %u bytes, not %lu: bsd/sys/hakios.input.h and this file disagree\n",
			    size, sizeof(struct hakios_battery_state));
		}
		return;
	}
	if (battery == NULL) {
		HakiosBattery * made = OSTypeAlloc(HakiosBattery);

		if ((platform = IOService::getPlatform()) == NULL || made == NULL || !made->init()) {
			OSSafeReleaseNULL(made);
			return;
		}
		made->report(b);        /* (the properties are there before anybody finds the service) */
		if (!made->attach(platform)) {
			made->release();
			return;
		}
		made->setName(k61_hud_enabled() ? "AppleSmartBattery" : "HakiosBattery");
		IOLog("adsp: battmgr: r956-k61-hud=%u(class=AppleSmartBattery+AppleARMPMUCharger,name_match=6,amp64=1,battdata=1,ptd=1,chg_v3=1,fuxi_sign=1)\n",
		    k61_hud_enabled() ? 1u : 0u);
		if (!made->start(platform)) {
			made->detach(platform);
			made->release();
			return;
		}
		made->registerService();
		battery = made;
		k56_post_register_push = true;
		battery->report(b);
		/* (64-bit rounding, as in report(): no signed overflow on a large value from the DSP) */
		IOLog("HakiosBattery: the battery's power source is up: %d%%, %s\n", (int) (((int64_t) b->percent_hundredths + 50) / 100),
		    b->external ? (b->status == 1 ? "charging" : "on a charger, not charging") : "not on a charger");
		return;
	}
	battery->report(b);
}
