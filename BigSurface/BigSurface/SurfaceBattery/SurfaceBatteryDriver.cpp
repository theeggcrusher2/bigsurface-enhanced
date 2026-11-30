//
//  SurfaceBatteryDriver.cpp
//  SurfaceBattery
//
//  Copyright © 2022 Xia Shangning. All rights reserved.
//

#include <VirtualSMCSDK/kern_vsmcapi.hpp>
#include <Headers/kern_util.hpp>

#include "SurfaceBatteryDriver.hpp"
#include "KeyImplementations.hpp"
#include <IOKit/battery/AppleSmartBatteryCommands.h>

#define super IOService
OSDefineMetaClassAndStructors(SurfaceBatteryDriver, IOService)

SurfaceThermalState SurfaceBatteryDriver::thermal {};

static UInt64 msSince(UInt64 then) {
    UInt64 now, ns;
    clock_get_uptime(&now);
    absolutetime_to_nanoseconds(now - then, &ns);
    return ns / 1000000;
}

void SurfaceBatteryDriver::thermalKeyRead() {
    UInt64 now;
    clock_get_uptime(&now);
    atomic_store_explicit(&thermal.lastKeyRead, now, memory_order_relaxed);
}

void SurfaceBatteryDriver::eventReceived(SurfaceBatteryNub *sender, SurfaceBatteryEventType type) {
    // Called on the SSH work loop, defer the actual work to ours; signals coalesce until it runs
    switch (type) {
        case SurfaceBatteryInformationChanged:
            // Like Linux' spwr_battery_recheck_full(): re-read STA, BIX and BST
            OSBitOrAtomic(EventBatteryInformation, &events);
            break;
        case SurfaceAdaptorStatusChanged:
            // Linux' "battery update quirk": with a full battery SAM sends no BST event when the
            // adapter changes, and the state only changes a few seconds later
            OSBitOrAtomic(EventAdaptor, &events);
            break;
        case SurfaceBatteryStatusChanged:
            break;
        default:
            DBG_LOG("WTF? Unknown event type");
            return;
    }
    update_bst->interruptOccurred(nullptr, this, 0);
}

bool SurfaceBatteryDriver::updateBatteryInformation() {
    SurfaceBatteryBIX raw;
    OSArray *bix = nullptr;
    if (nub->getBatteryInformation(1, &raw) != kIOReturnSuccess || !(bix = SurfaceBatteryNub::createBIXArray(&raw))) {
        LOG("Failed to get battery information extended from SSH!");
        bix_fail = true;
        return false;
    }
    BatteryManager::getShared()->updateBatteryInfoExtended(1, bix);
    bix->flushCollection();
    OSSafeReleaseNULL(bix);
    bix_fail = false;

    // Like Linux, (re-)arm the battery alarm at the design warning capacity on attach
    if (!trip_point_set && raw.design_cap_warn && raw.design_cap_warn != BatteryInfo::ValueUnknown) {
        if (nub->setBatteryTripPoint(1, raw.design_cap_warn) == kIOReturnSuccess)
            trip_point_set = true;
        else
            LOG("Failed to set battery trip point");
    }
    return true;
}

void SurfaceBatteryDriver::updateBatteryStatus(IOInterruptEventSource *sender, int count) {
    if (!awake)
        return;

    // Taken before anything is read: an event arriving later signals update_bst again
    UInt32 ev = OSBitAndAtomic(0, &events);
    if (ev & (EventBatteryInformation | EventResume))
        bix_fail = true;
    if (ev & EventResume)
        trip_point_set = false;
    if (ev & EventAdaptor)
        adapter_recheck = true;

    UInt32 psr;
    bool connected = false;

    timer->cancelTimeout();
    if (nub->getAdaptorStatus(&psr) != kIOReturnSuccess) {
        LOG("Failed to get power source status from SSH!");
        goto fail;
    }
    power_connected = BatteryManager::getShared()->updateAdapterStatus(1, psr);
    BatteryManager::getShared()->externalPowerNotify(power_connected);

    if (nub->getBatteryConnection(1, &connected) != kIOReturnSuccess) {
        LOG("Failed to get battery connection status from SSH!");
        goto fail;
    }
    if (!connected) {
        // Removed (e.g. the Surface Book 3 base): forget it, read BIX again when it is back
        BatteryManager::getShared()->updateBatteryInfoExtended(1, nullptr);
        bix_fail = true;
        trip_point_set = false;
    } else {
        // BIX is refreshed every minute, on BIX events and after errors
        if ((bix_fail || BatteryManager::getShared()->needUpdateBIX(1)) && !updateBatteryInformation())
            goto fail;

        UInt16 temp = 0;
        UInt32 bst[4];
        if (nub->getBatteryStatus(1, bst, &temp) != kIOReturnSuccess) {
            LOG("Failed to get BST from SSH!");
            goto fail;
        }
        BatteryManager::getShared()->updateBatteryStatus(1, bst);
        if (temp)
            BatteryManager::getShared()->updateBatteryTemperature(1, temp);
    }
    BatteryManager::getShared()->informStatusChanged();

    timer->setTimeoutMS(adapter_recheck ? BST_ADAPTER_RECHECK : BST_UPDATE_NORMAL);
    adapter_recheck = false;
    update_failed = false;
    return;
fail:
    // One quick retry, then the normal interval so a SAM without a battery is not kept busy
    timer->setTimeoutMS(update_failed ? BST_UPDATE_NORMAL : BST_UPDATE_RETRY);
    update_failed = true;
}

void SurfaceBatteryDriver::pollBatteryStatus(IOTimerEventSource *sender) {
    updateBatteryStatus(nullptr, 0);
}

void SurfaceBatteryDriver::updateThermalSensors() {
    UInt16 sensors = nub->getTemperatureSensors();
    if (!sensors)
        return;

    OSDictionary *temps = OSDictionary::withCapacity(SURFACE_TEMP_SENSOR_MAX);
    for (UInt8 i = 1; i <= SURFACE_TEMP_SENSOR_MAX; i++) {
        const char *name = nub->getTemperatureSensorName(i);
        UInt16 dk;
        // One try: a sensor that does not answer keeps its last value until the next round
        if (!name || nub->getTemperature(i, &dk, 1) != kIOReturnSuccess)
            continue;
        // 0.1 Kelvin to 0.1 degree Celsius, like Linux surface_temp
        SInt16 dc = (SInt16)((SInt32)dk - 2731);
        atomic_store_explicit(&thermal.temperature[i - 1], dc, memory_order_relaxed);
        if (OSNumber *value = temps ? OSNumber::withNumber((SInt64)dc, 32) : nullptr) {
            temps->setObject(name, value);
            value->release();
        }
    }
    clock_get_uptime(&thermal_last_update);
    if (temps) {
        setProperty("Temperatures (0.1 C)", temps);
        temps->release();
    }
}

void SurfaceBatteryDriver::pollThermalStatus(IOTimerEventSource *sender) {
    if (!awake)
        return;

    UInt16 rpm;
    if (nub->hasFan() && nub->getFanSpeed(&rpm) == kIOReturnSuccess) {
        atomic_store_explicit(&thermal.fanRPM, rpm, memory_order_relaxed);
        // SAM does not report the fan's range, so F0Mx grows with the fastest speed seen
        if (rpm > atomic_load_explicit(&thermal.fanMaxRPM, memory_order_relaxed))
            atomic_store_explicit(&thermal.fanMaxRPM, rpm, memory_order_relaxed);
        setProperty("Fan Speed (RPM)", rpm, 16);
    }

    // Sensors are refreshed with the fan while an app reads their keys, rarely otherwise
    UInt64 last_read = atomic_load_explicit(&thermal.lastKeyRead, memory_order_relaxed);
    bool in_use = last_read && msSince(last_read) < THERMAL_KEYS_IN_USE;
    if (in_use || !thermal_last_update || msSince(thermal_last_update) >= THERMAL_SENSORS_IDLE)
        updateThermalSensors();

    thermal_timer->setTimeoutMS(THERMAL_UPDATE_INTERVAL);
}

SMC_KEY SurfaceBatteryDriver::thermalSensorKey(UInt8 sensor, const SMC_KEY *used, size_t used_count) {
    /*
     * The SAM sensors only have names like I_RTS1, their position is not known, so they are
     * "Thermal Zone" keys by default. ThermalSensorKeys (sensor name -> 4 character key) maps
     * them to other keys, e.g. ones an app shows by name.
     */
    SMC_KEY key = KeyTZ0C(sensor - 1);
    OSDictionary *map = OSDynamicCast(OSDictionary, getProperty("ThermalSensorKeys"));
    OSString *custom = map ? OSDynamicCast(OSString, map->getObject(nub->getTemperatureSensorName(sensor))) : nullptr;
    if (custom) {
        const char *k = custom->getCStringNoCopy();
        if (custom->getLength() == 4 && k[0] == 'T')
            key = SMC_MAKE_IDENTIFIER(k[0], k[1], k[2], k[3]);
        else
            LOG("Ignoring ThermalSensorKeys entry %s for %s, keys are 4 characters starting with T", k, nub->getTemperatureSensorName(sensor));
    }
    for (size_t i = 0; i < used_count; i++) {
        if (used[i] == key) {
            LOG("SMC key of thermal sensor %s is already used, leaving the sensor out", nub->getTemperatureSensorName(sensor));
            return 0;
        }
    }
    return key;
}

void SurfaceBatteryDriver::addThermalKeys() {
    if (nub->hasFan()) {
        // Like Linux surface_fan, only the speed is known; the range is a guess that grows (see F0Mx)
        OSNumber *max = OSDynamicCast(OSNumber, getProperty("FanMaxRPM"));
        atomic_store_explicit(&thermal.fanMaxRPM, max && max->unsigned16BitValue() ? max->unsigned16BitValue() : FAN_MAX_RPM_DEFAULT, memory_order_relaxed);

        SMCFanDescription desc = {};
        desc.zone = 1;
        desc.location = 13;     // CENTER_MID_REAR
        strlcpy(desc.function, "System Fan", sizeof(desc.function));
        VirtualSMCAPI::addKey(KeyFNum, vsmcPlugin.data, VirtualSMCAPI::valueWithUint8(1, nullptr, SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ));
        VirtualSMCAPI::addKey(KeyF0Ac(0), vsmcPlugin.data, VirtualSMCAPI::valueWithFp(0, SmcKeyTypeFpe2, new F0Ac));
        VirtualSMCAPI::addKey(KeyF0ID(0), vsmcPlugin.data, VirtualSMCAPI::valueWithData(reinterpret_cast<const SMC_DATA *>(&desc), sizeof(desc), SmcKeyTypeFds, nullptr, SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ));
        // The fan may stop when idle (Laptop 5), and SAM cannot be told a minimum
        VirtualSMCAPI::addKey(KeyF0Mn(0), vsmcPlugin.data, VirtualSMCAPI::valueWithFp(0, SmcKeyTypeFpe2, nullptr, SMC_KEY_ATTRIBUTE_READ));
        VirtualSMCAPI::addKey(KeyF0Mx(0), vsmcPlugin.data, VirtualSMCAPI::valueWithFp(0, SmcKeyTypeFpe2, new F0Mx));
    }

    UInt16 sensors = nub->getTemperatureSensors();
    SMC_KEY used[SURFACE_TEMP_SENSOR_MAX];
    size_t used_count = 0;
    OSDictionary *keys = OSDictionary::withCapacity(SURFACE_TEMP_SENSOR_MAX);
    for (UInt8 i = 1; i <= SURFACE_TEMP_SENSOR_MAX; i++) {
        if (!(sensors & BIT(i - 1)))
            continue;
        SMC_KEY key = thermalSensorKey(i, used, used_count);
        if (!key)
            continue;
        used[used_count++] = key;
        VirtualSMCAPI::addKey(key, vsmcPlugin.data, VirtualSMCAPI::valueWithSp(0, SmcKeyTypeSp78, new ThermalSensorKey(i - 1)));
        // Shows which SMC key carries which sensor
        // SMC_MAKE_IDENTIFIER keeps the first character in the lowest byte
        char name[5] = {(char)key, (char)(key >> 8), (char)(key >> 16), (char)(key >> 24), '\0'};
        if (OSString *value = keys ? OSString::withCString(name) : nullptr) {
            keys->setObject(nub->getTemperatureSensorName(i), value);
            value->release();
        }
    }
    if (keys) {
        setProperty("Thermal Sensor SMC Keys", keys);
        keys->release();
    }
}

void SurfaceBatteryDriver::applyPerformanceMode() {
    // Like Linux, the profile is only written when the user chose one, SAM keeps its own otherwise
    OSNumber *mode = OSDynamicCast(OSNumber, getProperty("PerformanceMode"));
    if (!mode)
        return;
    UInt32 m = mode->unsigned32BitValue();
    if (nub->setPerformanceMode(m) != kIOReturnSuccess)
        LOG("Set performance mode %u failed!", m);
}

IOService *SurfaceBatteryDriver::probe(IOService *provider, SInt32 *score) {
	if (!super::probe(provider, score))
        return nullptr;

    if (!OSDynamicCast(SurfaceBatteryNub, provider))
        return nullptr;

    //TODO: SurfaceBook series have two batteries
//    OSNumber *bat_cnt_prop = OSDynamicCast(OSNumber, getProperty("BatteryCount"));
    UInt32 bat_cnt = 1;
//    if (bat_cnt_prop) {
//        bat_cnt = bat_cnt_prop->unsigned32BitValue();
//    } else {
//        LOG("Fall back to default: battery count = 1");
//    }
    // The battery state and its VirtualSMC plugin exist once, a second instance must not start
    if (!BatteryManager::createShared(bat_cnt, 1)) {
        LOG("Battery manager exists already, not starting another battery driver");
        return nullptr;
    }

	//TODO: implement the keys below as well
	// IB0R: sp4s or sp5s
	// IBAC: sp7s
	// PB0R = IB0R * VP0R

	return this;
}

bool SurfaceBatteryDriver::start(IOService *provider) {
	if (!super::start(provider))
		return false;

	// Kept until free(): setProperties() may come from user space while we are terminated
	nub = OSDynamicCast(SurfaceBatteryNub, provider);
	nub->retain();

	// AppleSMC presence is a requirement, wait for it.
	auto dict = nameMatching("AppleSMC");
	auto applesmc = waitForMatchingService(dict);
    OSSafeReleaseNULL(dict);
	if (!applesmc) {
		LOG("Timeout in waiting for AppleSMC");
		return false;
	}
    OSSafeReleaseNULL(applesmc);

    const UInt8 adaptCount = BatteryManager::getShared()->adapterCount;
    const UInt8 batCount = min(BatteryManager::getShared()->batteryCount, MaxIndexCount);
    UInt32 mode;

    work_loop = IOWorkLoop::workLoop();
    if (!work_loop) {
        LOG("Could not get work loop!");
        return false;
    }

    timer = IOTimerEventSource::timerEventSource(this, OSMemberFunctionCast(IOTimerEventSource::Action, this, &SurfaceBatteryDriver::pollBatteryStatus));
    if (!timer) {
        LOG("Could not create timer!");
        goto exit;
    }
    work_loop->addEventSource(timer);

    if (nub->hasFan() || nub->getTemperatureSensors()) {
        thermal_timer = IOTimerEventSource::timerEventSource(this, OSMemberFunctionCast(IOTimerEventSource::Action, this, &SurfaceBatteryDriver::pollThermalStatus));
        if (!thermal_timer) {
            LOG("Could not create thermal timer!");
            goto exit;
        }
        work_loop->addEventSource(thermal_timer);
    }

    update_bst = IOInterruptEventSource::interruptEventSource(this, OSMemberFunctionCast(IOInterruptEventAction, this, &SurfaceBatteryDriver::updateBatteryStatus));
    if (!update_bst) {
        LOG("Could not create interrupt event!");
        goto exit;
    }
    work_loop->addEventSource(update_bst);

    if (nub->registerBatteryEvent(this, OSMemberFunctionCast(SurfaceBatteryNub::EventHandler, this, &SurfaceBatteryDriver::eventReceived)) != kIOReturnSuccess) {
        LOG("Battery event registration failed!");
        goto exit;
    }

    if (nub->getPerformanceMode(&mode) == kIOReturnSuccess)
        LOG("Current performance mode: %u", mode);

	//WARNING: watch out, key addition is sorted here!
	if (adaptCount > 0) {
		VirtualSMCAPI::addKey(KeyACEN, vsmcPlugin.data, VirtualSMCAPI::valueWithUint8(0, new ACIN));
		VirtualSMCAPI::addKey(KeyACFP, vsmcPlugin.data, VirtualSMCAPI::valueWithFlag(false, new ACIN));
		VirtualSMCAPI::addKey(KeyACID, vsmcPlugin.data, VirtualSMCAPI::valueWithData(nullptr, 8, SmcKeyTypeCh8s, new ACID));
		VirtualSMCAPI::addKey(KeyACIN, vsmcPlugin.data, VirtualSMCAPI::valueWithFlag(false, new ACIN));
	}

	for (UInt8 i = 0; i < batCount; i++) {
		VirtualSMCAPI::addKey(KeyB0AC(i), vsmcPlugin.data, VirtualSMCAPI::valueWithSint16(400, new B0AC(i), SMC_KEY_ATTRIBUTE_PRIVATE_WRITE|SMC_KEY_ATTRIBUTE_WRITE|SMC_KEY_ATTRIBUTE_READ));
		VirtualSMCAPI::addKey(KeyB0AV(i), vsmcPlugin.data, VirtualSMCAPI::valueWithUint16(13000, new B0AV(i)));
		VirtualSMCAPI::addKey(KeyB0BI(i), vsmcPlugin.data, VirtualSMCAPI::valueWithUint8(1, new B0BI(i)));
		VirtualSMCAPI::addKey(KeyB0CT(i), vsmcPlugin.data, VirtualSMCAPI::valueWithUint16(1, new B0CT(i), SMC_KEY_ATTRIBUTE_PRIVATE_WRITE|SMC_KEY_ATTRIBUTE_WRITE|SMC_KEY_ATTRIBUTE_READ));
		VirtualSMCAPI::addKey(KeyB0FC(i), vsmcPlugin.data, VirtualSMCAPI::valueWithUint16(4000, new B0FC(i), SMC_KEY_ATTRIBUTE_PRIVATE_WRITE|SMC_KEY_ATTRIBUTE_WRITE|SMC_KEY_ATTRIBUTE_READ));
		VirtualSMCAPI::addKey(KeyB0PS(i), vsmcPlugin.data, VirtualSMCAPI::valueWithData(nullptr, 2, SmcKeyTypeHex, new B0PS(i), SMC_KEY_ATTRIBUTE_PRIVATE_WRITE|SMC_KEY_ATTRIBUTE_WRITE|SMC_KEY_ATTRIBUTE_READ));
		VirtualSMCAPI::addKey(KeyB0RM(i), vsmcPlugin.data, VirtualSMCAPI::valueWithUint16(2000, new B0RM(i), SMC_KEY_ATTRIBUTE_PRIVATE_WRITE|SMC_KEY_ATTRIBUTE_WRITE|SMC_KEY_ATTRIBUTE_READ));
		VirtualSMCAPI::addKey(KeyB0St(i), vsmcPlugin.data, VirtualSMCAPI::valueWithData(nullptr, 2, SmcKeyTypeHex, new B0St(i), SMC_KEY_ATTRIBUTE_PRIVATE_WRITE|SMC_KEY_ATTRIBUTE_WRITE|SMC_KEY_ATTRIBUTE_READ));
		VirtualSMCAPI::addKey(KeyB0TF(i), vsmcPlugin.data, VirtualSMCAPI::valueWithUint16(0, new B0TF(i)));
		// Only with a battery temperature: otherwise apps would show a battery at 0 C
		if (nub->hasBatteryTemperature()) {
			VirtualSMCAPI::addKey(KeyTB0T(i+1), vsmcPlugin.data, VirtualSMCAPI::valueWithSp(0, SmcKeyTypeSp78, new TB0T(i)));
			if (i == 0)
				VirtualSMCAPI::addKey(KeyTB0T(0), vsmcPlugin.data, VirtualSMCAPI::valueWithSp(0, SmcKeyTypeSp78, new TB0T(0)));
		}
	}

	VirtualSMCAPI::addKey(KeyBATP, vsmcPlugin.data, VirtualSMCAPI::valueWithFlag(true, new BATP));
	VirtualSMCAPI::addKey(KeyBBAD, vsmcPlugin.data, VirtualSMCAPI::valueWithFlag(false, new BBAD));
	VirtualSMCAPI::addKey(KeyBBIN, vsmcPlugin.data, VirtualSMCAPI::valueWithFlag(true, new BBIN));
	VirtualSMCAPI::addKey(KeyBFCL, vsmcPlugin.data, VirtualSMCAPI::valueWithUint8(100, new BFCL, SMC_KEY_ATTRIBUTE_READ | SMC_KEY_ATTRIBUTE_WRITE));
	VirtualSMCAPI::addKey(KeyBNum, vsmcPlugin.data, VirtualSMCAPI::valueWithUint8(1, new BNum));
	VirtualSMCAPI::addKey(KeyBRSC, vsmcPlugin.data, VirtualSMCAPI::valueWithUint16(40, new BRSC, SMC_KEY_ATTRIBUTE_READ | SMC_KEY_ATTRIBUTE_WRITE | SMC_KEY_ATTRIBUTE_PRIVATE_WRITE));
	VirtualSMCAPI::addKey(KeyBSIn, vsmcPlugin.data, VirtualSMCAPI::valueWithUint8(0, new BSIn));

	VirtualSMCAPI::addKey(KeyCHBI, vsmcPlugin.data, VirtualSMCAPI::valueWithUint16(0, new CHBI));
	VirtualSMCAPI::addKey(KeyCHBV, vsmcPlugin.data, VirtualSMCAPI::valueWithUint16(8000, new CHBV));
	VirtualSMCAPI::addKey(KeyCHLC, vsmcPlugin.data, VirtualSMCAPI::valueWithUint8(1, new CHLC));

    for (UInt8 i = 0; i < batCount; i++) {
        VirtualSMCAPI::addKey(KeyBC1V(i+1), vsmcPlugin.data, VirtualSMCAPI::valueWithUint16(defaultBatteryCellVoltage, new BC1V(i)));
    }

    addThermalKeys();

	qsort(const_cast<VirtualSMCKeyValue *>(vsmcPlugin.data.data()), vsmcPlugin.data.size(), sizeof(VirtualSMCKeyValue), VirtualSMCKeyValue::compare);

    PMinit();
    nub->joinPMtree(this);
    registerPowerDriver(this, myIOPMPowerStates, kIOPMNumberPowerStates);

	vsmcNotifier = VirtualSMCAPI::registerHandler(vsmcNotificationHandler, this);
    if (!vsmcNotifier) {
        PMstop();
        goto exit;
    }

    registerService();
	return true;
exit:
    releaseResources();
    return false;
}

bool SurfaceBatteryDriver::vsmcNotificationHandler(void *sensors, void *refCon, IOService *vsmc, IONotifier *notifier) {
	if (sensors && vsmc) {
		auto &plugin = static_cast<SurfaceBatteryDriver *>(sensors)->vsmcPlugin;
		auto ret = vsmc->callPlatformFunction(VirtualSMCAPI::SubmitPlugin, true, sensors, &plugin, nullptr, nullptr);
		if (ret == kIOReturnSuccess) {
			IOLog("SurfaceBatteryDriver::Plugin submitted\n");
			return true;
		} else
            IOLog("SurfaceBatteryDriver::Plugin submission failure %X\n", ret);
	}
	return false;
}

void SurfaceBatteryDriver::stop(IOService *provider) {
    /*
     * A submitted VirtualSMC plugin cannot be withdrawn, but its keys only read the
     * BatteryManager singleton, which is never freed. So it is safe to tear down here,
     * the keys simply keep reporting the last known state.
     */
    LOG("Stopping, battery state will no longer be updated");
    if (vsmcNotifier) {
        vsmcNotifier->remove();
        vsmcNotifier = nullptr;
    }
    PMstop();
    releaseResources();
    super::stop(provider);
}

void SurfaceBatteryDriver::free() {
    OSSafeReleaseNULL(nub);
    super::free();
}

void SurfaceBatteryDriver::releaseResources() {
    if (nub)
        nub->unregisterBatteryEvent(this);
    if (timer) {
        timer->cancelTimeout();
        timer->disable();
        work_loop->removeEventSource(timer);
        OSSafeReleaseNULL(timer);
    }
    if (thermal_timer) {
        thermal_timer->cancelTimeout();
        thermal_timer->disable();
        work_loop->removeEventSource(thermal_timer);
        OSSafeReleaseNULL(thermal_timer);
    }
    if (update_bst) {
        update_bst->disable();
        work_loop->removeEventSource(update_bst);
        OSSafeReleaseNULL(update_bst);
    }
    OSSafeReleaseNULL(work_loop);
}

IOReturn SurfaceBatteryDriver::setProperties(OSObject *props) {
    OSDictionary* dict = OSDynamicCast(OSDictionary, props);
    if (!dict)
        return kIOReturnBadArgument;
    if (isInactive() || !nub)
        return kIOReturnNotReady;

    OSNumber *mode = OSDynamicCast(OSNumber, dict->getObject("PerformanceMode"));
    if (!mode)
        return kIOReturnUnsupported;

    UInt32 m = mode->unsigned32BitValue();
    if (m < SurfacePerformanceModeRecommended || m > SurfacePerformanceModeBestPerformance) {
        LOG("Invalid performance mode %u, valid values are 1-4", m);
        return kIOReturnBadArgument;
    }
    LOG("Set performance mode to %u", m);
    if (nub->setPerformanceMode(m) != kIOReturnSuccess) {
        LOG("Set performance mode failed!");
        return kIOReturnError;
    }
    // Remember it, it is re-applied after waking up
    setProperty("PerformanceMode", m, 32);
    return kIOReturnSuccess;
}

IOReturn SurfaceBatteryDriver::setPowerState(unsigned long whichState, IOService *device) {
    if (device != this)
        return kIOReturnInvalid;
    if (whichState == 0) {
        if (awake) {
            awake = false;
            timer->cancelTimeout();
            timer->disable();
            if (thermal_timer) {
                thermal_timer->cancelTimeout();
                thermal_timer->disable();
            }
            update_bst->disable();
            DBG_LOG("Going to sleep");
        }
    } else {
        if (!awake) {
            OSBitOrAtomic(EventResume, &events);
            awake = true;
            timer->enable();
            update_bst->enable();
            // Run the first update on our work loop, not on the power management thread
            update_bst->interruptOccurred(nullptr, this, 0);
            if (thermal_timer) {
                thermal_timer->enable();
                thermal_timer->setTimeoutMS(THERMAL_UPDATE_INTERVAL);
            }
            applyPerformanceMode();
            DBG_LOG("Woke up");
        }
    }
    return kIOPMAckImplied;
}
