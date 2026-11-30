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

volatile UInt16 SurfaceBatteryDriver::fan_rpm = 0;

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
    if (!temps)
        return;
    for (UInt8 i = 1; i <= SURFACE_TEMP_SENSOR_MAX; i++) {
        const char *name = nub->getTemperatureSensorName(i);
        UInt16 dk;
        if (!name || nub->getTemperature(i, &dk) != kIOReturnSuccess)
            continue;
        // 0.1 Kelvin to 0.1 degree Celsius
        OSNumber *value = OSNumber::withNumber((SInt64)dk - 2731, 32);
        if (value) {
            temps->setObject(name, value);
            value->release();
        }
    }
    setProperty("Temperatures (0.1 C)", temps);
    temps->release();
}

void SurfaceBatteryDriver::pollThermalStatus(IOTimerEventSource *sender) {
    if (!awake)
        return;

    UInt16 rpm;
    if (nub->hasFan() && nub->getFanSpeed(&rpm) == kIOReturnSuccess) {
        fan_rpm = rpm;
        setProperty("Fan Speed (RPM)", rpm, 16);
    }
    if (thermal_ticks++ % THERMAL_SENSOR_UPDATE_TICKS == 0)
        updateThermalSensors();

    thermal_timer->setTimeoutMS(THERMAL_UPDATE_INTERVAL);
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

    nub = OSDynamicCast(SurfaceBatteryNub, provider);
    if (!nub)
        return nullptr;

    //TODO: SurfaceBook series have two batteries
//    OSNumber *bat_cnt_prop = OSDynamicCast(OSNumber, getProperty("BatteryCount"));
    UInt32 bat_cnt = 1;
//    if (bat_cnt_prop) {
//        bat_cnt = bat_cnt_prop->unsigned32BitValue();
//    } else {
//        LOG("Fall back to default: battery count = 1");
//    }
    BatteryManager::createShared(bat_cnt, 1);

	//TODO: implement the keys below as well
	// IB0R: sp4s or sp5s
	// IBAC: sp7s
	// PB0R = IB0R * VP0R

	return this;
}

bool SurfaceBatteryDriver::start(IOService *provider) {
	if (!super::start(provider))
		return false;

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
		VirtualSMCAPI::addKey(KeyTB0T(i+1), vsmcPlugin.data, VirtualSMCAPI::valueWithSp(0, SmcKeyTypeSp78, new TB0T(i)));
        if (i == 0)
            VirtualSMCAPI::addKey(KeyTB0T(0), vsmcPlugin.data, VirtualSMCAPI::valueWithSp(0, SmcKeyTypeSp78, new TB0T(0)));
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

    if (nub->hasFan()) {
        VirtualSMCAPI::addKey(KeyFNum, vsmcPlugin.data, VirtualSMCAPI::valueWithUint8(1, nullptr, SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ));
        VirtualSMCAPI::addKey(KeyF0Ac(0), vsmcPlugin.data, VirtualSMCAPI::valueWithFp(0, SmcKeyTypeFpe2, new F0Ac));
    }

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
