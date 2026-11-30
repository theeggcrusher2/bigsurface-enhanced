//
//  SurfaceHIDNub.cpp
//  SurfaceSerialHubDevices
//
//  Created by Xavier on 2022/5/20.
//  Copyright © 2022 Xia Shangning. All rights reserved.
//

#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/hid/IOHIDElement.h>
#include "SurfaceHIDNub.hpp"

#define super SurfaceSerialHubClient
OSDefineMetaClassAndStructors(SurfaceHIDNub, SurfaceSerialHubClient)

bool SurfaceHIDNub::attach(IOService* provider) {
    SurfaceSerialHubDriver *hub = OSDynamicCast(SurfaceSerialHubDriver, provider);
    if (!hub || !super::attach(provider))
        return false;

    /*
     * Kept until free(), not cleared in detach(): our clients may call in from threads that
     * IOKit does not serialise with termination. The hub fails such requests once it stops.
     */
    if (!ssh) {
        ssh = hub;
        ssh->retain();
    }
    return true;
}

void SurfaceHIDNub::free() {
    OSSafeReleaseNULL(ssh);
    super::free();
}

bool SurfaceHIDNub::start(IOService *provider) {
    if (!super::start(provider))
        return false;
    
    SurfaceHIDDescriptor desc;
    tid = ssh->hidTargetID();
    touchpad = ssh->hasFeature(SurfaceSAMFeatureHIDTouchpad);
    // Only the Surface Laptop 1/2 have the legacy keyboard, do not wait for it on other known models
    legacy = ssh->hasFeature(SurfaceSAMFeatureLegacyKeyboard) || !ssh->isKnownModel();
    if (!legacy || getHIDDescriptor(SurfaceLegacyKeyboardDevice, &desc) != kIOReturnSuccess) {
        legacy = false;
        if (getHIDDescriptor(SurfaceKeyboardDevice, &desc) != kIOReturnSuccess)
            return false;
    }
    if (legacy)
        touchpad = false;
    LOG("HID version %d, tid %d%s", !legacy+1, tid, touchpad ? ", touchpad" : "");
    setProperty(SURFACE_LEGACY_HID_STRING, legacy);
    
    PMinit();
    ssh->joinPMtree(this);
    registerPowerDriver(this, myIOPMPowerStates, kIOPMNumberPowerStates);
    
    registerService();
    return true;
}

void SurfaceHIDNub::stop(IOService *provider) {
    unregisterHIDEvent(target);
    super::stop(provider);
}

IOReturn SurfaceHIDNub::setPowerState(unsigned long whichState, IOService *device) {
    if (device != this)
        return kIOReturnInvalid;
    return kIOPMAckImplied;
}

IOReturn SurfaceHIDNub::registerHIDEvent(OSObject* owner, EventHandler _handler) {
    if (!owner || !_handler)
        return kIOReturnError;
    if (target) {
        LOG("HID event already registered for a handler!");
        return kIOReturnNoResources;
    }
    
    // Set before enabling the events, one may arrive right away
    target = owner;
    handler = _handler;

    // Like Linux' surface_hid and surface_kbd, input events are not sequenced
    IOReturn ret;
    if (legacy)
        ret = ssh->registerEvent(this, SurfaceSerialEventHostManagedV1, SSH_TC_KBD, SurfaceLegacyKeyboardDevice, false);
    else {
        ret = ssh->registerEvent(this, SurfaceSerialEventHostManagedV2, SSH_TC_HID, SurfaceKeyboardDevice, false, tid);
        // The touchpad is a separate device, the keyboard works without it
        if (ret == kIOReturnSuccess && touchpad &&
            ssh->registerEvent(this, SurfaceSerialEventHostManagedV2, SSH_TC_HID, SurfaceTouchpadDevice, false, tid) != kIOReturnSuccess) {
            LOG("Could not enable touchpad events, continuing without touchpad");
            touchpad = false;
        }
    }
    if (ret != kIOReturnSuccess) {
        target = nullptr;
        handler = nullptr;
    }
    return ret;
}

void SurfaceHIDNub::unregisterHIDEvent(OSObject* owner) {
    if (!target)
        return;
    if (target == owner) {
        if (legacy)
            ssh->unregisterEvent(this, SurfaceSerialEventHostManagedV1, SSH_TC_KBD, SurfaceLegacyKeyboardDevice);
        else {
            ssh->unregisterEvent(this, SurfaceSerialEventHostManagedV2, SSH_TC_HID, SurfaceKeyboardDevice);
            if (touchpad)
                ssh->unregisterEvent(this, SurfaceSerialEventHostManagedV2, SSH_TC_HID, SurfaceTouchpadDevice);
        }
        target = nullptr;
        handler = nullptr;
    } else
        LOG("HID event not registered for this handler!");
}

void SurfaceHIDNub::eventReceived(UInt8 tc, UInt8 tid, UInt8 iid, UInt8 cid, UInt8 *data_buffer, UInt16 length) {
    SurfaceHIDDeviceType device;
    if (legacy) {
        if ((cid != SSH_EVENT_CID_KBD_INPUT_GENERIC && cid != SSH_EVENT_CID_KBD_INPUT_HOTKEYS)
            || tid != SSH_TID_SECONDARY
            || iid != SurfaceLegacyKeyboardDevice)
            goto error;
        
        device = SurfaceLegacyKeyboardDevice;
    } else {
        if (cid != SSH_EVENT_CID_HID_INPUT || tid != this->tid)
            goto error;
        
        if (iid == SurfaceKeyboardDevice)
            device = SurfaceKeyboardDevice;
        else if (iid == SurfaceTouchpadDevice && touchpad)
            device = SurfaceTouchpadDevice;
        else
            goto error;
    }
    
    if (handler)
        handler(target, this, device, data_buffer, length);
    return;
    
error:
    DBG_LOG("Unknown HID event with tid: %d, iid: %d, cid: %d, data_len: %d", tid, iid, cid, length);
}

IOReturn SurfaceHIDNub::getHIDDescriptor(SurfaceHIDDeviceType device, SurfaceHIDDescriptor *desc) {
    return getDescriptorData(device, SurfaceHIDDescriptorEntry, reinterpret_cast<UInt8 *>(desc), sizeof(SurfaceHIDDescriptor));
}

IOReturn SurfaceHIDNub::getHIDAttributes(SurfaceHIDDeviceType device, SurfaceHIDAttributes *attr) {
    return getDescriptorData(device, SurfaceHIDAttributesEntry, reinterpret_cast<UInt8 *>(attr), sizeof(SurfaceHIDAttributes));
}

IOReturn SurfaceHIDNub::getReportDescriptor(SurfaceHIDDeviceType device, UInt8 *buffer, UInt16 len) {
    return getDescriptorData(device, SurfaceReportDescriptorEntry, buffer, len);
}

IOReturn SurfaceHIDNub::getDescriptorData(SurfaceHIDDeviceType device, SurfaceHIDDescriptorEntryType entry, UInt8 *buffer, UInt16 buffer_len) {
    if (legacy)
        return getLegacyData(device, entry, buffer, buffer_len);
    else
        return getData(device, entry, buffer, buffer_len);
}

IOReturn SurfaceHIDNub::getLegacyData(SurfaceHIDDeviceType device, SurfaceHIDDescriptorEntryType entry, UInt8 *buffer, UInt16 buffer_len) {
    return ssh->getResponse(SSH_TC_KBD, SSH_TID_SECONDARY, device, SSH_CID_KBD_GET_DESCRIPTOR, reinterpret_cast<UInt8 *>(&entry), 1, true, buffer, buffer_len);
}

IOReturn SurfaceHIDNub::getData(SurfaceHIDDeviceType device, SurfaceHIDDescriptorEntryType entry, UInt8 *buffer, UInt16 buffer_len) {
    // Read in slices like Linux' ssam_hid_get_descriptor(), 0x76 is what the Windows driver uses
    UInt8 cache[SURFACE_HID_DESC_HEADER_SIZE + 0x76];
    SurfaceHIDDescriptorBufferHeader *slice = reinterpret_cast<SurfaceHIDDescriptorBufferHeader *>(cache);
    const UInt16 slice_len = sizeof(cache) - SURFACE_HID_DESC_HEADER_SIZE;
    UInt32 offset = 0;

    slice->finished = false;
    while (!slice->finished && offset < buffer_len) {
        slice->entry = entry;
        slice->offset = offset;
        slice->length = slice_len;
        slice->finished = false;

        if (ssh->getResponse(SSH_TC_HID, tid, device, SSH_CID_HID_GET_DESCRIPTOR, cache, SURFACE_HID_DESC_HEADER_SIZE, true, cache, sizeof(cache)) != kIOReturnSuccess) {
            LOG("Failed to get data from SSH!");
            return kIOReturnError;
        }

        offset = slice->offset;
        UInt32 length = slice->length;

        // Don't mess stuff up in case we receive garbage.
        if (length > slice_len || offset > buffer_len) {
            LOG("Received bogus data!");
            return kIOReturnError;
        }
        if (offset + length > buffer_len) {
            LOG("Not enough space for buffer, need at least %u", offset + length);
            length = buffer_len - offset;
        }

        memcpy(buffer + offset, &slice->data[0], length);
        offset += length;
    }

    if (offset != buffer_len) {
        LOG("Unexpected descriptor length: got %u, expected %u", offset, buffer_len);
        return kIOReturnError;
    }
    return kIOReturnSuccess;
}

IOReturn SurfaceHIDNub::getHIDRawReport(SurfaceHIDDeviceType device, UInt8 report_id, UInt8 *buffer, UInt16 len) {
    if (legacy) {
        UInt8 payload = 0;
        UInt8 report[SURFACE_LEGACY_FEAT_REPORT_SIZE];
        
        if (len < SURFACE_LEGACY_FEAT_REPORT_SIZE)
            return kIOReturnNoSpace;
        
        IOReturn ret = ssh->getResponse(SSH_TC_KBD, SSH_TID_SECONDARY, device, SSH_CID_KBD_GET_FEAT_REPORT, &payload, 1, true, report, SURFACE_LEGACY_FEAT_REPORT_SIZE);
        if (ret != kIOReturnSuccess)
            return ret;
        if (report[0] != report_id)
            return kIOReturnUnsupported;
        
        memcpy(buffer, report, SURFACE_LEGACY_FEAT_REPORT_SIZE);
        return kIOReturnSuccess;
    }
    // Like Linux, the buffer length is only the maximum, SAM may answer with less
    return ssh->getResponse(SSH_TC_HID, tid, device, SSH_CID_HID_GET_FEAT_REPORT, &report_id, 1, true, buffer, len);
}

IOReturn SurfaceHIDNub::setHIDRawReport(SurfaceHIDDeviceType device, UInt8 report_id, bool feature, UInt8 *buffer, UInt16 len) {
    // The legacy keyboard has no output reports (Linux uses one only for the caps lock LED)
    if (legacy)
        return kIOReturnUnsupported;
    if (!buffer || !len)
        return kIOReturnBadArgument;
    UInt8 cid = feature ? SSH_CID_HID_SET_FEAT_REPORT : SSH_CID_HID_OUT_REPORT;
    buffer[0] = report_id;
    return ssh->sendCommand(SSH_TC_HID, tid, device, cid, buffer, len, true) ? kIOReturnSuccess : kIOReturnError;
}
