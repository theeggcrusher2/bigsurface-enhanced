//
//  SurfaceButtonDriver.hpp
//  SurfaceButton
//
//  Created by Xavier on 22/03/2021.
//  Copyright © 2021 Xia Shangning. All rights reserved.
//

#include "SurfaceButtonDriver.hpp"

#define super IOService
OSDefineMetaClassAndStructors(SurfaceButtonDriver, IOService)

VoodooGPIO* SurfaceButtonDriver::getGPIOController() {
    // Wait for GPIO controller, up to 1 second
    VoodooGPIO* gpio_controller = VoodooGPIO::waitForController(1000000000);
    if (gpio_controller != NULL)
        DBG_LOG("Got GPIO Controller! %s", gpio_controller->getName());

    return gpio_controller;
}

IOReturn SurfaceButtonDriver::parseButtonResources(VoodooACPIResourcesParser* parser1, VoodooACPIResourcesParser* parser2, VoodooACPIResourcesParser* parser3) {
    OSObject *result = nullptr;
    OSData *data = nullptr;
    if (acpi_device->evaluateObject("_CRS", &result) != kIOReturnSuccess ||
        !(data = OSDynamicCast(OSData, result))) {
        LOG("Could not find or evaluate _CRS method");
        OSSafeReleaseNULL(result);
        return kIOReturnNotFound;
    }

    // There are three GPIO buttons so the CRS function returns in total 6 resources, GpioInt & GpioIo for each
    UInt8 const* crs = reinterpret_cast<UInt8 const*>(data->getBytesNoCopy());
    unsigned int length = data->getLength();
    UInt32 offset =  parser1->parseACPIResources(crs, 0, length);
    offset = parser2->parseACPIResources(crs, offset, length);
    parser3->parseACPIResources(crs, offset, length);

    OSSafeReleaseNULL(data);

    return kIOReturnSuccess;
}

IOReturn SurfaceButtonDriver::getDeviceResources() {
    VoodooACPIResourcesParser parser1, parser2, parser3;
    
    parseButtonResources(&parser1, &parser2, &parser3);

    if (parser1.found_gpio_interrupts && parser2.found_gpio_interrupts && parser3.found_gpio_interrupts) {
        DBG_LOG("Found valid GPIO interrupts");

        // Power Button, Volume Up Button, Volume Down Button
        setProperty("powerBtnGPIOPin", parser1.gpio_interrupts.pin_number, 16);
        setProperty("powerBtnGPIOIRQ", parser1.gpio_interrupts.irq_type, 16);

        gpio_pin[POWER_BUTTON_IDX] = parser1.gpio_interrupts.pin_number;
        gpio_irq[POWER_BUTTON_IDX] = parser1.gpio_interrupts.irq_type;
        
        setProperty("volUpBtnGPIOPin", parser2.gpio_interrupts.pin_number, 16);
        setProperty("volUpBtnGPIOIRQ", parser2.gpio_interrupts.irq_type, 16);

        gpio_pin[VOLUME_UP_BUTTON_IDX] = parser2.gpio_interrupts.pin_number;
        gpio_irq[VOLUME_UP_BUTTON_IDX] = parser2.gpio_interrupts.irq_type;
        
        setProperty("volDownBtnGPIOPin", parser3.gpio_interrupts.pin_number, 16);
        setProperty("volDownBtnGPIOIRQ", parser3.gpio_interrupts.irq_type, 16);

        gpio_pin[VOLUME_DOWN_BUTTON_IDX] = parser3.gpio_interrupts.pin_number;
        gpio_irq[VOLUME_DOWN_BUTTON_IDX] = parser3.gpio_interrupts.irq_type;
        
        return kIOReturnSuccess;
    }else{
        LOG("GPIO interrupts missing!");
        return kIOReturnError;
    }
}

void SurfaceButtonDriver::powerInterruptOccured(IOInterruptEventSource* src, int intCount) {
    if (!awake)
        return;
    handleButton(POWER_BUTTON_IDX, intCount);
}

void SurfaceButtonDriver::volumeUpInterruptOccured(IOInterruptEventSource* src, int intCount) {
    if (!awake)
        return;
    stopInterrupt(VOLUME_DOWN_BUTTON_IDX);
    handleButton(VOLUME_UP_BUTTON_IDX, intCount);
    startInterrupt(VOLUME_DOWN_BUTTON_IDX);
}

void SurfaceButtonDriver::volumeDownInterruptOccured(IOInterruptEventSource* src, int intCount) {
    if (!awake)
        return;
    stopInterrupt(VOLUME_UP_BUTTON_IDX);
    handleButton(VOLUME_DOWN_BUTTON_IDX, intCount);
    startInterrupt(VOLUME_UP_BUTTON_IDX);
}

/*
 * Like Linux gpio_keys (soc_button_array: the MSHW0040 buttons are active low), the state is
 * read from the pin. Some models were reported to read the same level all the time, so until a
 * button has read both levels, every edge toggles its state instead. `edges` is the number of
 * interrupts since the last run: an even number that ends where it started was a whole press
 * (or release), which is reported too instead of being lost.
 */
void SurfaceButtonDriver::handleButton(int btn_idx, int edges) {
    bool level = gpio_controller->getPinStatus(gpio_pin[btn_idx]);
    levels_seen[btn_idx] |= level ? BIT(1) : BIT(0);
    bool current = btn_status[btn_idx];
    bool pressed = levels_seen[btn_idx] == (BIT(0) | BIT(1)) ? level : current ^ (edges & 1);

    if (pressed == current && edges >= 2)
        report(btn_idx, !current);
    if (pressed != btn_status[btn_idx])
        report(btn_idx, pressed);
}

void SurfaceButtonDriver::report(int btn_idx, bool pressed) {
    btn_status[btn_idx] = pressed;
    DBG_LOG("%s %s!", BTN_DESCRIPTION[btn_idx], pressed ? "pressed" : "released");
    button_device->simulateKeyboardEvent(BTN_CMD_PAGE[btn_idx], BTN_CMD[btn_idx], pressed);
}

IOService *SurfaceButtonDriver::probe(IOService *provider, SInt32 *score){
    if (!super::probe(provider, score))
        return nullptr;
    
    acpi_device = OSDynamicCast(IOACPIPlatformDevice, provider);
    if (!acpi_device)
        return nullptr;
    
    if (getDeviceResources() != kIOReturnSuccess) {
        LOG("Could not parse GPIO infos");
        return nullptr;
    }
    
    // Published only once it has fully started, no extra delay needed
    gpio_controller = getGPIOController();
    if (!gpio_controller) {
        LOG("Could not find GPIO controller, exiting");
        return nullptr;
    }

    LOG("Surface ACPI button device found!");
    
    return this;
}

bool SurfaceButtonDriver::start(IOService *provider) {
    if (!super::start(provider))
        return false;

    work_loop = IOWorkLoop::workLoop();
    if (!work_loop) {
        LOG("Could not get work loop");
        goto exit;
    }
    interrupt_source[POWER_BUTTON_IDX] = IOInterruptEventSource::interruptEventSource(this, OSMemberFunctionCast(IOInterruptEventAction, this, &SurfaceButtonDriver::powerInterruptOccured), this, POWER_BUTTON_IDX);
    interrupt_source[VOLUME_UP_BUTTON_IDX] = IOInterruptEventSource::interruptEventSource(this, OSMemberFunctionCast(IOInterruptEventAction, this, &SurfaceButtonDriver::volumeUpInterruptOccured), this, VOLUME_UP_BUTTON_IDX);
    interrupt_source[VOLUME_DOWN_BUTTON_IDX] = IOInterruptEventSource::interruptEventSource(this, OSMemberFunctionCast(IOInterruptEventAction, this, &SurfaceButtonDriver::volumeDownInterruptOccured), this, VOLUME_DOWN_BUTTON_IDX);
    if (!interrupt_source[POWER_BUTTON_IDX] || !interrupt_source[VOLUME_UP_BUTTON_IDX] || !interrupt_source[VOLUME_DOWN_BUTTON_IDX]) {
        LOG("Could not create interrupt event source");
        goto exit;
    }
    work_loop->addEventSource(interrupt_source[POWER_BUTTON_IDX]);
    work_loop->addEventSource(interrupt_source[VOLUME_UP_BUTTON_IDX]);
    work_loop->addEventSource(interrupt_source[VOLUME_DOWN_BUTTON_IDX]);
    
    button_device = OSTypeAlloc(SurfaceButtonDevice);
    if (!button_device || !button_device->init() || !button_device->attach(this) || !button_device->start(this)) {
        LOG("Failed to init and start Surface Button HID Device!");
        goto exit;
    }
    
    PMinit();
    acpi_device->joinPMtree(this);
    registerPowerDriver(this, myIOPMPowerStates, kIOPMNumberPowerStates);
    
    return true;
exit:
    releaseResources();
    return false;
}

void SurfaceButtonDriver::stop(IOService *provider) {
    PMstop();
    releaseResources();
    super::stop(provider);
}

IOReturn SurfaceButtonDriver::setPowerState(unsigned long whichState, IOService *whatDevice) {
    if (whatDevice != this)
        return kIOReturnInvalid;
    if (whichState == 0) {
        if (awake) {
            stopInterrupt(POWER_BUTTON_IDX);
            stopInterrupt(VOLUME_UP_BUTTON_IDX);
            stopInterrupt(VOLUME_DOWN_BUTTON_IDX);
            // Nothing stays held across sleep, e.g. the power button that put the system to sleep
            for (int i = 0; i < BTN_CNT; i++) {
                if (btn_status[i])
                    report(i, false);
            }
            DBG_LOG("Going to sleep");
            awake = false;
        }
    } else {
        if (!awake) {
            awake = true;
            IOSleep(100);   // Wait for SSH to notify d0-entry and display-on
            startInterrupt(POWER_BUTTON_IDX);
            startInterrupt(VOLUME_UP_BUTTON_IDX);
            startInterrupt(VOLUME_DOWN_BUTTON_IDX);
            DBG_LOG("Woke up");
        }
    }
    return kIOPMAckImplied;
}

IOReturn SurfaceButtonDriver::enableInterrupt(int source) {
    return gpio_controller->enableInterrupt(gpio_pin[source]);
}

IOReturn SurfaceButtonDriver::disableInterrupt(int source) {
    return gpio_controller->disableInterrupt(gpio_pin[source]);
}

IOReturn SurfaceButtonDriver::getInterruptType(int source, int* interrupt_type) {
    return gpio_controller->getInterruptType(gpio_pin[source], interrupt_type);
}

IOReturn SurfaceButtonDriver::registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refcon) {
    gpio_controller->setInterruptTypeForPin(gpio_pin[source], gpio_irq[source]);
    return gpio_controller->registerInterrupt(gpio_pin[source], target, handler, refcon);
}

IOReturn SurfaceButtonDriver::unregisterInterrupt(int source) {
    return gpio_controller->unregisterInterrupt(gpio_pin[source]);
}

void SurfaceButtonDriver::startInterrupt(int source) {
    if (is_interrupt_started[source])
        return;

    interrupt_source[source]->enable();
    is_interrupt_started[source] = true;
}

void SurfaceButtonDriver::stopInterrupt(int source) {
    if (!is_interrupt_started[source])
        return;

    interrupt_source[source]->disable();
    is_interrupt_started[source] = false;
}

void SurfaceButtonDriver::releaseResources() {
    if (interrupt_source[POWER_BUTTON_IDX]) {
        stopInterrupt(POWER_BUTTON_IDX);
        work_loop->removeEventSource(interrupt_source[POWER_BUTTON_IDX]);
        OSSafeReleaseNULL(interrupt_source[POWER_BUTTON_IDX]);
    }
    if (interrupt_source[VOLUME_UP_BUTTON_IDX]) {
        stopInterrupt(VOLUME_UP_BUTTON_IDX);
        work_loop->removeEventSource(interrupt_source[VOLUME_UP_BUTTON_IDX]);
        OSSafeReleaseNULL(interrupt_source[VOLUME_UP_BUTTON_IDX]);
    }
    if (interrupt_source[VOLUME_DOWN_BUTTON_IDX]) {
        stopInterrupt(VOLUME_DOWN_BUTTON_IDX);
        work_loop->removeEventSource(interrupt_source[VOLUME_DOWN_BUTTON_IDX]);
        OSSafeReleaseNULL(interrupt_source[VOLUME_DOWN_BUTTON_IDX]);
    }
    OSSafeReleaseNULL(work_loop);
    
    OSSafeReleaseNULL(button_device);
}
