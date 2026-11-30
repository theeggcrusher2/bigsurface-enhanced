//
//  SurfaceHIDDevice.cpp
//  SurfaceHID
//
//  Created by Xavier on 2022/5/20.
//  Copyright © 2022 Xia Shangning. All rights reserved.
//

#include "SurfaceHIDDevice.hpp"

#define super IOHIDDevice

#define SURFACE_HID_MAX_RAW_REPORT_LEN  2048    // largest SAM message, feature reports can exceed input reports
OSDefineMetaClassAndStructors(SurfaceHIDDevice, IOHIDDevice);

bool SurfaceHIDDevice::attach(IOService* provider) {
    // Validate first, so a device that is not usable is never attached
    SurfaceHIDDriver *driver = OSDynamicCast(SurfaceHIDDriver, provider);
    if (!driver)
        return false;
    api = driver;
    if (!readDescriptors() || !super::attach(provider)) {
        api = nullptr;
        return false;
    }
    // Kept until free(), not cleared in detach(): IOHIDFamily may ask for reports while we terminate
    api->retain();
    return true;
}

void SurfaceHIDDevice::free() {
    OSSafeReleaseNULL(api);
    super::free();
}

bool SurfaceHIDDevice::readDescriptors() {
    if (api->getHIDDescriptor(device, &descriptor) != kIOReturnSuccess) {
        LOG("Failed to get HID descriptor!");
        return false;
    }
    if (descriptor.desc_len != sizeof(SurfaceHIDDescriptor)) {
        LOG("Unexpected HID descriptor length: got %u, expected %lu", descriptor.desc_len, sizeof(SurfaceHIDDescriptor));
        return false;
    }
    if (descriptor.desc_type != kIOUSBDecriptorTypeHID) {
        LOG("Unexpected HID descriptor type: got %#04x, expected %#04x", descriptor.desc_type, kIOUSBDecriptorTypeHID);
        return false;
    }
    if (descriptor.num_descriptors != 1) {
        LOG("Unexpected number of descriptors: got %u, expected 1", descriptor.num_descriptors);
        return false;
    }
    if (descriptor.report_desc_type != kIOUSBDecriptorTypeReport) {
        LOG("Unexpected report descriptor type: got %#04x, expected %#04x", descriptor.report_desc_type, kIOUSBDecriptorTypeReport);
        return false;
    }
    
    if (api->getHIDAttributes(device, &attributes) != kIOReturnSuccess) {
        LOG("Failed to get HID attributes!");
        return false;
    }
    if (attributes.length != sizeof(SurfaceHIDAttributes)) {
        LOG("Unexpected attribute length: got %u, expected %lu\n", attributes.length, sizeof(SurfaceHIDAttributes));
        return false;
    }

    return true;
}

bool SurfaceHIDDevice::handleStart(IOService *provider) {
    if (!super::handleStart(provider))
        return false;
    
    setName(device_name);
    
    setProperty("AppleVendorSupported", kOSBooleanTrue);
    setProperty("Built-In", kOSBooleanTrue);
    setProperty("HIDDefaultBehavior", kOSBooleanTrue);

    return true;
}

IOReturn SurfaceHIDDevice::getReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) {
    // Like Linux' surface_hid_raw_request(), SAM only serves feature reports on request
    if (reportType != kIOHIDReportTypeFeature)
        return kIOReturnUnsupported;

    UInt8 report_id = options & 0xff;
    UInt16 buffer_len = (UInt16)min(report->getLength(), (IOByteCount)SURFACE_HID_MAX_RAW_REPORT_LEN);
    if (!buffer_len)
        return kIOReturnBadArgument;
    // SAM may answer with fewer bytes than asked for, the rest reads as zero
    UInt8 *buffer = IONew(UInt8, buffer_len);
    if (!buffer)
        return kIOReturnNoMemory;
    memset(buffer, 0, buffer_len);
    IOReturn ret = api->getRawReport(device, report_id, buffer, buffer_len);
    if (ret == kIOReturnSuccess)
        report->writeBytes(0, buffer, buffer_len);
    else
        LOG("Get feature report %u failed (%x)", report_id, ret);
    IODelete(buffer, UInt8, buffer_len);
    return ret;
}

IOReturn SurfaceHIDDevice::setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) {
    if (reportType != kIOHIDReportTypeFeature && reportType != kIOHIDReportTypeOutput)
        return kIOReturnUnsupported;

    UInt8 report_id = options & 0xff;
    UInt16 buffer_len = (UInt16)min(report->getLength(), (IOByteCount)SURFACE_HID_MAX_RAW_REPORT_LEN);
    if (!buffer_len)
        return kIOReturnBadArgument;
    UInt8 *buffer = IONew(UInt8, buffer_len);
    if (!buffer)
        return kIOReturnNoMemory;
    report->readBytes(0, buffer, buffer_len);
    IOReturn ret = api->setRawReport(device, report_id, reportType == kIOHIDReportTypeFeature, buffer, buffer_len);
    if (ret != kIOReturnSuccess)
        LOG("Set %s report %u failed (%x)", reportType == kIOHIDReportTypeFeature ? "feature" : "output", report_id, ret);
    IODelete(buffer, UInt8, buffer_len);
    return ret;
}

IOReturn SurfaceHIDDevice::newReportDescriptor(IOMemoryDescriptor **reportDescriptor) const {
    // The serial hub already retries requests that time out
    IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::withCapacity(descriptor.report_desc_len, kIODirectionNone);
    if (!desc)
        return kIOReturnNoMemory;
    if (api->getReportDescriptor(device, static_cast<UInt8 *>(desc->getBytesNoCopy()), descriptor.report_desc_len) != kIOReturnSuccess) {
        LOG("Failed to get report descriptor!");
        desc->release();
        return kIOReturnError;
    }
    desc->setLength(descriptor.report_desc_len);
    *reportDescriptor = desc;
    return kIOReturnSuccess;
}

OSString* SurfaceHIDDevice::newTransportString() const {
    return OSString::withCString("Surface Serial Hub");
}

OSString *SurfaceHIDDevice::newManufacturerString() const {
    return OSString::withCString("Microsoft Inc.");
}

OSNumber *SurfaceHIDDevice::newVendorIDNumber() const {
    return OSNumber::withNumber(attributes.vendor, 32);
}

OSNumber *SurfaceHIDDevice::newProductIDNumber() const {
    return OSNumber::withNumber(attributes.product, 32);
}

OSNumber *SurfaceHIDDevice::newLocationIDNumber() const {
    return OSNumber::withNumber(0x1000000, 32);
}

OSNumber *SurfaceHIDDevice::newCountryCodeNumber() const {
    return OSNumber::withNumber(descriptor.country_code, 32);
}

OSNumber *SurfaceHIDDevice::newVersionNumber() const {
    return OSNumber::withNumber(attributes.version, 32);
}

OSString *SurfaceHIDDevice::newProductString() const {
    return OSString::withCString(device_name);
}
