//
//  SurfaceHIDDriver.cpp
//  SurfaceHID
//
//  Created by Xavier on 2022/5/16.
//  Copyright © 2022 Xia Shangning. All rights reserved.
//

#include "SurfaceHIDDriver.hpp"
#include "SurfaceHIDDevice.hpp"
#include "HIDEventDriver/VoodooI2CMultitouchHIDEventDriver.hpp"

#define super IOService
OSDefineMetaClassAndStructors(SurfaceHIDDriver, IOService)

SurfaceHIDReportQueue *SurfaceHIDDriver::createQueue() {
    SurfaceHIDReportQueue *queue = IONew(SurfaceHIDReportQueue, 1);
    if (!queue)
        return nullptr;
    memset(queue, 0, sizeof(SurfaceHIDReportQueue));
    queue->lock = IOSimpleLockAlloc();
    if (!queue->lock) {
        IODelete(queue, SurfaceHIDReportQueue, 1);
        return nullptr;
    }
    return queue;
}

void SurfaceHIDDriver::destroyQueue(SurfaceHIDReportQueue **queue) {
    if (!*queue)
        return;
    IOSimpleLockFree((*queue)->lock);
    IODelete(*queue, SurfaceHIDReportQueue, 1);
    *queue = nullptr;
}

bool SurfaceHIDDriver::enqueueReport(SurfaceHIDReportQueue *queue, UInt8 *buffer, UInt16 len) {
    if (!queue || !len)
        return false;
    if (len > SURFACE_HID_MAX_REPORT_LEN) {
        LOG("HID report too long (%d bytes), dropped", len);
        return false;
    }
    UInt64 now;
    clock_get_uptime(&now);
    IOSimpleLockLock(queue->lock);
    if (queue->count == SURFACE_HID_REPORT_QUEUE_LEN) {
        // Should not happen, drop the oldest report so the latest state wins
        queue->head = (queue->head + 1) % SURFACE_HID_REPORT_QUEUE_LEN;
        queue->count--;
        queue->overflow = true;
    }
    UInt8 slot = (queue->head + queue->count) % SURFACE_HID_REPORT_QUEUE_LEN;
    memcpy(queue->data[slot], buffer, len);
    queue->length[slot] = len;
    queue->time[slot] = now;
    queue->count++;
    IOSimpleLockUnlock(queue->lock);
    return true;
}

void SurfaceHIDDriver::deliverReports(SurfaceHIDReportQueue *queue, IOBufferMemoryDescriptor *report, SurfaceHIDDevice *device) {
    if (!queue || !report || !device)
        return;
    while (true) {
        bool overflow;
        IOSimpleLockLock(queue->lock);
        if (!queue->count) {
            IOSimpleLockUnlock(queue->lock);
            break;
        }
        UInt8 slot = queue->head;
        UInt16 len = queue->length[slot];
        UInt64 time = queue->time[slot];
        report->setLength(len);
        report->writeBytes(0, queue->data[slot], len);
        queue->head = (queue->head + 1) % SURFACE_HID_REPORT_QUEUE_LEN;
        queue->count--;
        overflow = queue->overflow;
        queue->overflow = false;
        IOSimpleLockUnlock(queue->lock);

        if (overflow)
            LOG("HID report queue overflow, reports lost!");
        // Keep the arrival time: VoodooInput derives the scroll and pointer speed from it
        if (device->handleReportWithTime(time, report) != kIOReturnSuccess)
            LOG("Handle %s report error!", device->device_name);
        else if (device == keyboard && keyPressed(time))
            notifyKeyPressed(time);
    }
}

void SurfaceHIDDriver::collectKeyElements(OSArray *elements) {
    for (unsigned int i = 0; elements && i < elements->getCount(); i++) {
        IOHIDElement *element = OSDynamicCast(IOHIDElement, elements->getObject(i));
        if (!element)
            continue;
        if (element->getType() == kIOHIDElementTypeCollection) {
            collectKeyElements(element->getChildElements());
            continue;
        }
        // Modifiers do not count as typing (e.g. shift or command while clicking), like VoodooPS2
        UInt32 usage = element->getUsage();
        if (element->getUsagePage() == kHIDPage_KeyboardOrKeypad && usage >= kHIDUsage_KeyboardA &&
            usage < kHIDUsage_KeyboardLeftControl && kbd_keys->getNextIndexOfObject(element, 0) == (unsigned int)-1)
            kbd_keys->setObject(element);
    }
}

bool SurfaceHIDDriver::keyPressed(AbsoluteTime time) {
    // IOHIDDevice has just updated the elements of this report, with its time stamp
    for (unsigned int i = 0; kbd_keys && i < kbd_keys->getCount(); i++) {
        IOHIDElement *element = OSDynamicCast(IOHIDElement, kbd_keys->getObject(i));
        if (!element)
            continue;
        AbsoluteTime stamp = element->getTimeStamp();
        if (CMP_ABSOLUTETIME(&stamp, &time) == 0 && element->getValue() && !element->getValue(kIOHIDValueOptionsFlagPrevious))
            return true;
    }
    return false;
}

void SurfaceHIDDriver::notifyKeyPressed(AbsoluteTime time) {
    /*
     * The touchpad ignores touches that start right after typing (QuietTimeAfterTyping). With a
     * PS/2 keyboard VoodooPS2 tells it about key presses, the SAM keyboard does it here. The
     * event driver is a client of the touchpad device's IOHIDInterface.
     */
    if (!touchpad)
        return;
    UInt64 ns;
    absolutetime_to_nanoseconds(time, &ns);
    OSIterator *interfaces = touchpad->getClientIterator();
    if (!interfaces)
        return;
    while (IOService *interface = OSDynamicCast(IOService, interfaces->getNextObject())) {
        OSIterator *clients = interface->getClientIterator();
        if (!clients)
            continue;
        while (IOService *client = OSDynamicCast(IOService, clients->getNextObject())) {
            if (OSDynamicCast(VoodooI2CMultitouchHIDEventDriver, client))
                client->message(kKeyboardKeyPressTime, this, &ns);
        }
        clients->release();
    }
    interfaces->release();
}

void SurfaceHIDDriver::eventReceived(SurfaceHIDNub *sender, SurfaceHIDDeviceType device, UInt8 *buffer, UInt16 len) {
    // Called on the SSH work loop: queue the report and handle it on our own work loop
    if (!ready)
        return;
    
    switch (device) {
        case SurfaceLegacyKeyboardDevice:
        case SurfaceKeyboardDevice:
            if (enqueueReport(kbd_queue, buffer, len))
                kbd_interrupt->interruptOccurred(nullptr, this, 0);
            break;
        case SurfaceTouchpadDevice:
            if (!legacy && enqueueReport(tpd_queue, buffer, len))
                tpd_interrupt->interruptOccurred(nullptr, this, 0);
            break;
        default:
            DBG_LOG("WTF? Unknown event type %d", device);
            break;
    }
}

void SurfaceHIDDriver::keyboardInputReceived(IOInterruptEventSource *sender, int count) {
    deliverReports(kbd_queue, kbd_report, keyboard);
}

void SurfaceHIDDriver::touchpadInputReceived(IOInterruptEventSource *sender, int count) {
    deliverReports(tpd_queue, tpd_report, touchpad);
}

IOService *SurfaceHIDDriver::probe(IOService *provider, SInt32 *score) {
	if (!super::probe(provider, score))
        return nullptr;

    SurfaceHIDNub *hid_nub = OSDynamicCast(SurfaceHIDNub, provider);
    if (!hid_nub)
        return nullptr;
    
    OSBoolean *type = OSDynamicCast(OSBoolean, hid_nub->getProperty(SURFACE_LEGACY_HID_STRING));
    if (!type) {
        LOG("HID nub does not report its HID type");
        return nullptr;
    }
    legacy = type->getValue();
    
	return this;
}

bool SurfaceHIDDriver::start(IOService *provider) {
	if (!super::start(provider))
		return false;

    // Kept until free(): IOHIDFamily may still ask the devices for reports while we terminate
    nub = OSDynamicCast(SurfaceHIDNub, provider);
    nub->retain();

    work_loop = IOWorkLoop::workLoop();
    if (!work_loop) {
        LOG("Could not create work loop!");
        goto exit;
    }
    
    if (nub->registerHIDEvent(this, OSMemberFunctionCast(SurfaceHIDNub::EventHandler, this, &SurfaceHIDDriver::eventReceived)) != kIOReturnSuccess) {
        LOG("HID event registration failed!");
        goto exit;
    }
    
    // create keyboard & touchpad devices
    keyboard = OSTypeAlloc(SurfaceHIDDevice);
    if (!keyboard) {
        LOG("Could not create keyboard device");
        goto exit;
    }
    if (legacy) {
        keyboard->device = SurfaceLegacyKeyboardDevice;
        keyboard->device_name = "Surface Legacy Keyboard";
    } else {
        keyboard->device = SurfaceKeyboardDevice;
        keyboard->device_name = "Surface Keyboard";
    }
    if (!keyboard->init() || !keyboard->attach(this)) {
        LOG("Could not init keyboard device");
        OSSafeReleaseNULL(keyboard);
        goto exit;
    }
    if (!keyboard->start(this)) {
        keyboard->detach(this);
        OSSafeReleaseNULL(keyboard);
        LOG("Could not start keyboard device");
        goto exit;
    }
    kbd_keys = OSArray::withCapacity(64);
    if (kbd_keys)
        collectKeyElements(OSDynamicCast(OSArray, keyboard->getProperty(kIOHIDElementKey)));
    kbd_report = IOBufferMemoryDescriptor::withCapacity(SURFACE_HID_MAX_REPORT_LEN, kIODirectionNone);
    kbd_queue = createQueue();
    if (!kbd_report || !kbd_queue) {
        LOG("Could not allocate keyboard report buffers");
        goto exit;
    }
    kbd_interrupt = IOInterruptEventSource::interruptEventSource(this, OSMemberFunctionCast(IOInterruptEventAction, this, &SurfaceHIDDriver::keyboardInputReceived));
    if (!kbd_interrupt) {
        LOG("Could not create keyboard interrupt event!");
        goto exit;
    }
    work_loop->addEventSource(kbd_interrupt);
    kbd_interrupt->enable();

    // Like Linux, the touchpad is a device of its own: the keyboard keeps working without it
    if (!legacy && nub->hasTouchpad() && !startTouchpad())
        releaseTouchpad();
    ready = true;
    
	return true;
exit:
    releaseResources();
    return false;
}

bool SurfaceHIDDriver::startTouchpad() {
    tpd_report = IOBufferMemoryDescriptor::withCapacity(SURFACE_HID_MAX_REPORT_LEN, kIODirectionNone);
    tpd_queue = createQueue();
    if (!tpd_report || !tpd_queue) {
        LOG("Could not allocate touchpad report buffers");
        return false;
    }
    tpd_interrupt = IOInterruptEventSource::interruptEventSource(this, OSMemberFunctionCast(IOInterruptEventAction, this, &SurfaceHIDDriver::touchpadInputReceived));
    if (!tpd_interrupt || work_loop->addEventSource(tpd_interrupt) != kIOReturnSuccess) {
        LOG("Could not create touchpad interrupt event!");
        OSSafeReleaseNULL(tpd_interrupt);
        return false;
    }
    tpd_interrupt->enable();

    touchpad = OSTypeAlloc(SurfaceHIDDevice);
    if (!touchpad) {
        LOG("Could not create touchpad device");
        return false;
    }
    touchpad->device = SurfaceTouchpadDevice;
    touchpad->device_name = "Surface Touchpad";
    if (!touchpad->init() || !touchpad->attach(this)) {
        LOG("Could not init Surface touchpad device");
        OSSafeReleaseNULL(touchpad);
        return false;
    }
    if (!touchpad->start(this)) {
        touchpad->detach(this);
        OSSafeReleaseNULL(touchpad);
        LOG("Could not start Surface touchpad device, continuing without touchpad");
        return false;
    }
    return true;
}

void SurfaceHIDDriver::releaseTouchpad() {
    if (tpd_interrupt) {
        tpd_interrupt->disable();
        work_loop->removeEventSource(tpd_interrupt);
        OSSafeReleaseNULL(tpd_interrupt);
    }
    OSSafeReleaseNULL(tpd_report);
    destroyQueue(&tpd_queue);
    if (touchpad) {
        touchpad->stop(this);
        touchpad->detach(this);
        OSSafeReleaseNULL(touchpad);
    }
}

void SurfaceHIDDriver::stop(IOService *provider) {
    releaseResources();
    super::stop(provider);
}

void SurfaceHIDDriver::free() {
    OSSafeReleaseNULL(nub);
    super::free();
}

void SurfaceHIDDriver::releaseResources() {
    // No more events after unregistering: it is serialised with event delivery by the SSH gate
    ready = false;
    if (nub)
        nub->unregisterHIDEvent(this);
    if (kbd_interrupt) {
        kbd_interrupt->disable();
        work_loop->removeEventSource(kbd_interrupt);
        OSSafeReleaseNULL(kbd_interrupt);
    }
    releaseTouchpad();
    OSSafeReleaseNULL(work_loop);
    
    OSSafeReleaseNULL(kbd_report);
    destroyQueue(&kbd_queue);
    OSSafeReleaseNULL(kbd_keys);
    
    if (keyboard) {
        keyboard->stop(this);
        keyboard->detach(this);
        OSSafeReleaseNULL(keyboard);
    }
}

IOReturn SurfaceHIDDriver::getHIDDescriptor(SurfaceHIDDeviceType device, SurfaceHIDDescriptor *desc) {
    return nub->getHIDDescriptor(device, desc);
}

IOReturn SurfaceHIDDriver::getHIDAttributes(SurfaceHIDDeviceType device, SurfaceHIDAttributes *attr) {
    return nub->getHIDAttributes(device, attr);
}

IOReturn SurfaceHIDDriver::getReportDescriptor(SurfaceHIDDeviceType device, UInt8 *buffer, UInt16 len) {
    return nub->getReportDescriptor(device, buffer, len);
}

IOReturn SurfaceHIDDriver::getRawReport(SurfaceHIDDeviceType device, UInt8 report_id, UInt8 *buffer, UInt16 len) {
    return nub->getHIDRawReport(device, report_id, buffer, len);
}

IOReturn SurfaceHIDDriver::setRawReport(SurfaceHIDDeviceType device, UInt8 report_id, bool feature, UInt8 *buffer, UInt16 len) {
    return nub->setHIDRawReport(device, report_id, feature, buffer, len);
}
