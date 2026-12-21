/*
 * Copyright (c) 1998-2005 Apple Computer, Inc. All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 *
 * This file contains Original Code and/or Modifications of Original Code
 * as defined in and that are subject to the Apple Public Source License
 * Version 2.0 (the 'License'). You may not use this file except in
 * compliance with the License. The rights granted to you under the License
 * may not be used to create, or enable the creation or redistribution of,
 * unlawful or unlicensed copies of an Apple operating system, or to
 * circumvent, violate, or enable the circumvention or violation of, any
 * terms of an Apple operating system software license agreement.
 *
 * Please obtain a copy of the License at
 * http://www.opensource.apple.com/apsl/ and read it before using this file.
 *
 * The Original Code and all software distributed under the License are
 * distributed on an 'AS IS' basis, WITHOUT WARRANTY OF ANY KIND, EITHER
 * EXPRESS OR IMPLIED, AND APPLE HEREBY DISCLAIMS ALL SUCH WARRANTIES,
 * INCLUDING WITHOUT LIMITATION, ANY WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE, QUIET ENJOYMENT OR NON-INFRINGEMENT.
 * Please see the License for the specific language governing rights and
 * limitations under the License.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */

#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include "../../bsd/dev/lmi/lmi_battery.h"
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <os/log.h>

#define super IOService

OSDefineMetaClassAndStructors(IOPMPowerSource, IOService)

/* Adapted from k60pro-ios26 RedwoodBattery.cpp & k30pro-ios16 hakios.battery.c for K30 Pro PM8150B. */
class LMIPowerSource : public IOPMPowerSource
{
	OSDeclareDefaultStructors(LMIPowerSource);

private:
	void setNumberProp(const char *key, long long value)
	{
		const OSSymbol *sym = OSSymbol::withCString(key);
		OSNumber *n = OSNumber::withNumber((unsigned long long)value, 32);
		if (sym != nullptr && n != nullptr) {
			setPSProperty(sym, n);
		}
		OSSafeReleaseNULL(n);
		OSSafeReleaseNULL(sym);
	}

	void setFlagProp(const char *key, bool value)
	{
		const OSSymbol *sym = OSSymbol::withCString(key);
		if (sym != nullptr) {
			setPSProperty(sym, value ? kOSBooleanTrue : kOSBooleanFalse);
		}
		OSSafeReleaseNULL(sym);
	}

	void setObjProp(const char *key, OSObject *value)
	{
		const OSSymbol *sym = OSSymbol::withCString(key);
		if (sym != nullptr && value != nullptr) {
			setPSProperty(sym, value);
		}
		OSSafeReleaseNULL(sym);
	}

public:
	void update(const lmi_battery_sample &sample)
	{
		const uint32_t design_mah = 4700; /* Redmi K30 Pro (BM4Q) nominal 4700 mAh */
		uint32_t pct = sample.percent > 100 ? 100 : sample.percent;
		bool charging = sample.external && sample.status != 2;

		setBatteryInstalled(sample.present);
		setExternalConnected(sample.external);
		setExternalChargeCapable(sample.external);
		setIsCharging(charging);
		setFlagProp("FullyCharged", sample.external && (sample.full || pct == 100));
		setFlagProp("AppleRawExternalConnected", sample.external);
		setMaxCapacity(100);
		setCurrentCapacity(pct);
		setVoltage(sample.voltage_mv);
		setAmperage(sample.current_ma);
		setNumberProp("InstantAmperage", sample.current_ma);
		setNumberProp("Temperature", sample.temperature_hundredths);
		setNumberProp("DesignCapacity", design_mah);
		setNumberProp("NominalChargeCapacity", design_mah);
		setNumberProp("AppleRawMaxCapacity", design_mah);
		setNumberProp("AppleRawCurrentCapacity", (design_mah * pct) / 100);

		if (sample.external) {
			OSDictionary *adapter = OSDictionary::withCapacity(6);
			if (adapter != nullptr) {
				long long mv = 5000;
				long long ma = sample.current_ma > 500 ? sample.current_ma : 1500;
				OSNumber *n;
				if ((n = OSNumber::withNumber((unsigned long long)((mv * ma + 500000) / 1000000), 32)) != nullptr) {
					adapter->setObject(kIOPMPSAdapterDetailsWattsKey, n);
					n->release();
				}
				if ((n = OSNumber::withNumber((unsigned long long)ma, 32)) != nullptr) {
					adapter->setObject(kIOPMPSAdapterDetailsAmperageKey, n);
					n->release();
				}
				if ((n = OSNumber::withNumber((unsigned long long)mv, 32)) != nullptr) {
					adapter->setObject(kIOPMPSAdapterDetailsVoltage, n);
					n->release();
				}
				/* kIOPSFamilyCodeUSBChargingPortDedicated (0xe0004004) or USBHost (0xe0004000) */
				if ((n = OSNumber::withNumber(0xe0004004ULL, 32)) != nullptr) {
					adapter->setObject(kIOPMPSAdapterDetailsFamilyKey, n);
					n->release();
				}
				adapter->setObject("IsWireless", kOSBooleanFalse);
				setObjProp(kIOPMPSAdapterDetailsKey, adapter);
				adapter->release();
			}
		} else {
			OSDictionary *none = OSDictionary::withCapacity(1);
			OSNumber *n = OSNumber::withNumber(0ULL, 32);
			if (none != nullptr && n != nullptr) {
				none->setObject(kIOPMPSAdapterDetailsFamilyKey, n);
				setObjProp(kIOPMPSAdapterDetailsKey, none);
			}
			OSSafeReleaseNULL(n);
			OSSafeReleaseNULL(none);
		}
		updateStatus();
	}
};

OSDefineMetaClassAndStructors(LMIPowerSource, IOPMPowerSource)

/* Called only by the LMI SPMI polling thread. */
void
lmi_battery_publish(const lmi_battery_sample *sample)
{
	static LMIPowerSource *source;
	if (source != nullptr) {
		source->update(*sample);
		return;
	}

	IOService *provider = IOService::getPlatform();
	if (provider == nullptr) {
		return;
	}
	LMIPowerSource *battery = OSTypeAlloc(LMIPowerSource);
	if (battery == nullptr || !battery->init()) {
		OSSafeReleaseNULL(battery);
		return;
	}
	/* Populate properties BEFORE attach/start/registerService so powerd sees them immediately. */
	battery->update(*sample);
	if (!battery->attach(provider)) {
		battery->release();
		return;
	}
	battery->setName("LMIPowerSource");
	if (!battery->start(provider)) {
		battery->detach(provider);
		battery->release();
		return;
	}
	battery->registerService();
	source = battery;
	IOLog("LMIPowerSource: up (%u%%, %u mV, %d mA, %s)\n",
	    sample->percent, sample->voltage_mv, sample->current_ma,
	    sample->external ? (sample->full ? "full on charger" : "charging") : "discharging");
}

/* Publish IODeviceTree:/product/camera "flash" so MobileGestalt reports camera-flash=YES. */
void
lmi_torch_publish_dt(void)
{
	static bool published = false;
	if (published) {
		return;
	}
	IORegistryEntry *product = IORegistryEntry::fromPath("/product", gIODTPlane);
	if (product == nullptr) {
		return;
	}
	IORegistryEntry *camera = IORegistryEntry::fromPath("/product/camera", gIODTPlane);
	bool created = false;
	if (camera == nullptr) {
		camera = OSTypeAlloc(IORegistryEntry);
		if (camera != nullptr && camera->init((OSDictionary *)nullptr)) {
			camera->setName("camera");
			if (camera->attachToParent(product, gIODTPlane)) {
				created = true;
			} else {
				camera->release();
				camera = nullptr;
			}
		} else {
			OSSafeReleaseNULL(camera);
		}
	}
	if (camera != nullptr) {
		uint32_t one = 1;
		OSData *flash_val = OSData::withBytes(&one, sizeof(one));
		if (flash_val != nullptr) {
			camera->setProperty("flash", flash_val);
			flash_val->release();
		}
		published = true;
		IOLog("LMITorch: published IODeviceTree:/product/camera flash=1%s\n",
		    created ? " (new node)" : "");
		if (!created) {
			camera->release();
		}
	}
	product->release();
}

// *****************************************************************************
// powerSource
//
// Static initializer for IOPMPowerSource. Returns a new instance of the class
// which the caller must attach to the power plane.
// *****************************************************************************

IOPMPowerSource *IOPMPowerSource::powerSource(void)
{
	IOPMPowerSource *ps = new IOPMPowerSource;

	if (ps) {
		ps->init();
		return ps;
	}
	return NULL;
}

// *****************************************************************************
// init
//
// *****************************************************************************
bool
IOPMPowerSource::init(void)
{
	if (!super::init()) {
		return false;
	}

	nextInList = NULL;

	properties = OSDictionary::withCapacity(10);
	if (!properties) {
		return false;
	}
	properties->setCapacityIncrement(1);

	externalConnectedKey = OSSymbol::withCString(kIOPMPSExternalConnectedKey);
	externalChargeCapableKey = OSSymbol::withCString(kIOPMPSExternalChargeCapableKey);
	batteryInstalledKey = OSSymbol::withCString(kIOPMPSBatteryInstalledKey);
	chargingKey = OSSymbol::withCString(kIOPMPSIsChargingKey);
	warnLevelKey = OSSymbol::withCString(kIOPMPSAtWarnLevelKey);
	criticalLevelKey = OSSymbol::withCString(kIOPMPSAtCriticalLevelKey);
	currentCapacityKey = OSSymbol::withCString(kIOPMPSCurrentCapacityKey);
	maxCapacityKey = OSSymbol::withCString(kIOPMPSMaxCapacityKey);
	timeRemainingKey = OSSymbol::withCString(kIOPMPSTimeRemainingKey);
	amperageKey = OSSymbol::withCString(kIOPMPSAmperageKey);
	voltageKey = OSSymbol::withCString(kIOPMPSVoltageKey);
	cycleCountKey = OSSymbol::withCString(kIOPMPSCycleCountKey);
	adapterInfoKey = OSSymbol::withCString(kIOPMPSAdapterInfoKey);
	locationKey = OSSymbol::withCString(kIOPMPSLocationKey);
	errorConditionKey = OSSymbol::withCString(kIOPMPSErrorConditionKey);
	manufacturerKey = OSSymbol::withCString(kIOPMPSManufacturerKey);
	modelKey = OSSymbol::withCString(kIOPMPSModelKey);
	serialKey = OSSymbol::withCString(kIOPMPSSerialKey);
	batteryInfoKey = OSSymbol::withCString(kIOPMPSLegacyBatteryInfoKey);

	return true;
}

// *****************************************************************************
// free
//
// *****************************************************************************
void
IOPMPowerSource::free(void)
{
	if (properties) {
		properties->release();
	}
	if (externalConnectedKey) {
		externalConnectedKey->release();
	}
	if (externalChargeCapableKey) {
		externalChargeCapableKey->release();
	}
	if (batteryInstalledKey) {
		batteryInstalledKey->release();
	}
	if (chargingKey) {
		chargingKey->release();
	}
	if (warnLevelKey) {
		warnLevelKey->release();
	}
	if (criticalLevelKey) {
		criticalLevelKey->release();
	}
	if (currentCapacityKey) {
		currentCapacityKey->release();
	}
	if (maxCapacityKey) {
		maxCapacityKey->release();
	}
	if (timeRemainingKey) {
		timeRemainingKey->release();
	}
	if (amperageKey) {
		amperageKey->release();
	}
	if (voltageKey) {
		voltageKey->release();
	}
	if (cycleCountKey) {
		cycleCountKey->release();
	}
	if (adapterInfoKey) {
		adapterInfoKey->release();
	}
	if (errorConditionKey) {
		errorConditionKey->release();
	}
	if (manufacturerKey) {
		manufacturerKey->release();
	}
	if (modelKey) {
		modelKey->release();
	}
	if (serialKey) {
		serialKey->release();
	}
	if (locationKey) {
		locationKey->release();
	}
	if (batteryInfoKey) {
		batteryInfoKey->release();
	}

	super::free();
}

// *****************************************************************************
// updateStatus
//
// Update power source state in IORegistry and message interested clients
// notifying them of our change.
// *****************************************************************************
void
IOPMPowerSource::updateStatus(void)
{
	OSCollectionIterator            *iterator;
	OSObject                        *iteratorKey;
	OSObject                        *obj;

	// do nothing if settings haven't changed
	if (!settingsChangedSinceUpdate) {
		return;
	}

	iterator = OSCollectionIterator::withCollection(properties);
	if (!iterator) {
		return;
	}

	while ((iteratorKey = iterator->getNextObject())) {
		OSSymbol *key;

		key = OSDynamicCast(OSSymbol, iteratorKey);
		if (!key) {
			continue;
		}
		obj = properties->getObject(key);
		if (!obj) {
			continue;
		}
		setProperty(key, obj);
	}
	iterator->release();

	settingsChangedSinceUpdate = false;

	// And up goes the flare
	IOMessage notifyMessage = kIOPMMessageBatteryStatusHasChanged;
#if DEVELOPMENT || DEBUG
	os_log(OS_LOG_DEFAULT, "notify clients '%u'\n", (unsigned int)notifyMessage);
#endif
	messageClients(notifyMessage);
}


/*******************************************************************************
 *
 * PROTECTED Accessors. All the setters! Yay!
 *
 ******************************************************************************/

void
IOPMPowerSource::setPSProperty(const OSSymbol *key, OSObject *val)
{
	OSObject    *lastVal;

	if (!key || !val) {
		return;
	}

	// Compare new setting with existing setting; update
	// 'settingsChangedSinceUpdate' if the setting has changed.
	// If values are OSNumbers, do equality comparison.
	// Otherwise, just compare pointers.

	if ((lastVal = properties->getObject(key))) {
		if (val->isEqualTo(lastVal)) {
			// settings didn't change
		} else {
			// num val is not equal to last val
			settingsChangedSinceUpdate = true;
		}
	} else {
		// new setting; no last value
		settingsChangedSinceUpdate = true;
	}

	// here's the part where we go crazy.
	properties->setObject(key, val);
}



void
IOPMPowerSource::setExternalConnected(bool b)
{
	setPSProperty(externalConnectedKey,
	    b ? kOSBooleanTrue : kOSBooleanFalse);
}

void
IOPMPowerSource::setExternalChargeCapable(bool b)
{
	setPSProperty(externalChargeCapableKey,
	    b ? kOSBooleanTrue : kOSBooleanFalse);
}

void
IOPMPowerSource::setBatteryInstalled(bool b)
{
	setPSProperty(batteryInstalledKey,
	    b ? kOSBooleanTrue : kOSBooleanFalse);
}

void
IOPMPowerSource::setIsCharging(bool b)
{
	setPSProperty(chargingKey,
	    b ? kOSBooleanTrue : kOSBooleanFalse);
}

void
IOPMPowerSource::setAtWarnLevel(bool b)
{
	setPSProperty(warnLevelKey,
	    b ? kOSBooleanTrue : kOSBooleanFalse);
}

void
IOPMPowerSource::setAtCriticalLevel(bool b)
{
	setPSProperty(criticalLevelKey,
	    b ? kOSBooleanTrue : kOSBooleanFalse);
}


void
IOPMPowerSource::setCurrentCapacity(unsigned int val)
{
	OSNumber *n = OSNumber::withNumber(val, 32);
	setPSProperty(currentCapacityKey, n);
	n->release();
}

void
IOPMPowerSource::setMaxCapacity(unsigned int val)
{
	OSNumber *n = OSNumber::withNumber(val, 32);
	setPSProperty(maxCapacityKey, n);
	n->release();
}

void
IOPMPowerSource::setTimeRemaining(int val)
{
	OSNumber *n = OSNumber::withNumber(val, 32);
	setPSProperty(timeRemainingKey, n);
	n->release();
}

void
IOPMPowerSource::setAmperage(int val)
{
	OSNumber *n = OSNumber::withNumber(val, 32);
	setPSProperty(amperageKey, n);
	n->release();
}

void
IOPMPowerSource::setVoltage(unsigned int val)
{
	OSNumber *n = OSNumber::withNumber(val, 32);
	setPSProperty(voltageKey, n);
	n->release();
}

void
IOPMPowerSource::setCycleCount(unsigned int val)
{
	OSNumber *n = OSNumber::withNumber(val, 32);
	setPSProperty(cycleCountKey, n);
	n->release();
}

void
IOPMPowerSource::setAdapterInfo(int val)
{
	OSNumber *n = OSNumber::withNumber(val, 32);
	setPSProperty(adapterInfoKey, n);
	n->release();
}

void
IOPMPowerSource::setLocation(int val)
{
	OSNumber *n = OSNumber::withNumber(val, 32);
	setPSProperty(locationKey, n);
	n->release();
}

void
IOPMPowerSource::setErrorCondition(OSSymbol *s)
{
	setPSProperty(errorConditionKey, s);
}

void
IOPMPowerSource::setManufacturer(OSSymbol *s)
{
	setPSProperty(manufacturerKey, s);
}

void
IOPMPowerSource::setModel(OSSymbol *s)
{
	setPSProperty(modelKey, s);
}

void
IOPMPowerSource::setSerial(OSSymbol *s)
{
	setPSProperty(serialKey, s);
}

void
IOPMPowerSource::setLegacyIOBatteryInfo(OSDictionary *d)
{
	setPSProperty(batteryInfoKey, d);
}




/*******************************************************************************
 *
 * PUBLIC Accessors. All the getters! Boo!
 *
 ******************************************************************************/

OSObject *
IOPMPowerSource::getPSProperty(const OSSymbol *symmie)
{
	if (!symmie) {
		return NULL;
	}
	return properties->getObject(symmie);
}

bool
IOPMPowerSource::externalConnected(void)
{
	return kOSBooleanTrue == properties->getObject(externalConnectedKey);
}

bool
IOPMPowerSource::externalChargeCapable(void)
{
	return kOSBooleanTrue == properties->getObject(externalChargeCapableKey);
}

bool
IOPMPowerSource::batteryInstalled(void)
{
	return kOSBooleanTrue == properties->getObject(batteryInstalledKey);
}

bool
IOPMPowerSource::isCharging(void)
{
	return kOSBooleanTrue == properties->getObject(chargingKey);
}

bool
IOPMPowerSource::atWarnLevel(void)
{
	return kOSBooleanTrue == properties->getObject(warnLevelKey);
}

bool
IOPMPowerSource::atCriticalLevel(void)
{
	return kOSBooleanTrue == properties->getObject(criticalLevelKey);
}

unsigned int
IOPMPowerSource::currentCapacity(void)
{
	OSNumber        *n;
	n = OSDynamicCast(OSNumber, properties->getObject(currentCapacityKey));
	if (!n) {
		return 0;
	} else {
		return (unsigned int)n->unsigned32BitValue();
	}
}

unsigned int
IOPMPowerSource::maxCapacity(void)
{
	OSNumber        *n;
	n = OSDynamicCast(OSNumber, properties->getObject(maxCapacityKey));
	if (!n) {
		return 0;
	} else {
		return (unsigned int)n->unsigned32BitValue();
	}
}

unsigned int
IOPMPowerSource::capacityPercentRemaining(void)
{
	unsigned int _currentCapacity = currentCapacity();
	unsigned int _maxCapacity = maxCapacity();
	if (0 == _maxCapacity) {
		return 0;
	} else {
		return (100 * _currentCapacity) / _maxCapacity;
	}
}

int
IOPMPowerSource::timeRemaining(void)
{
	OSNumber        *n;
	n = OSDynamicCast(OSNumber, properties->getObject(timeRemainingKey));
	if (!n) {
		return 0;
	} else {
		return (int)n->unsigned32BitValue();
	}
}

int
IOPMPowerSource::amperage(void)
{
	OSNumber        *n;
	n = OSDynamicCast(OSNumber, properties->getObject(amperageKey));
	if (!n) {
		return 0;
	} else {
		return (int)n->unsigned32BitValue();
	}
}

unsigned int
IOPMPowerSource::voltage(void)
{
	OSNumber        *n;
	n = OSDynamicCast(OSNumber, properties->getObject(voltageKey));
	if (!n) {
		return 0;
	} else {
		return (unsigned int)n->unsigned32BitValue();
	}
}

unsigned int
IOPMPowerSource::cycleCount(void)
{
	OSNumber        *n;
	n = OSDynamicCast(OSNumber, properties->getObject(cycleCountKey));
	if (!n) {
		return 0;
	} else {
		return (unsigned int)n->unsigned32BitValue();
	}
}

int
IOPMPowerSource::adapterInfo(void)
{
	OSNumber        *n;
	n = OSDynamicCast(OSNumber, properties->getObject(adapterInfoKey));
	if (!n) {
		return 0;
	} else {
		return (int)n->unsigned32BitValue();
	}
}

int
IOPMPowerSource::location(void)
{
	OSNumber        *n;
	n = OSDynamicCast(OSNumber, properties->getObject(locationKey));
	if (!n) {
		return 0;
	} else {
		return (unsigned int)n->unsigned32BitValue();
	}
}

OSSymbol *
IOPMPowerSource::errorCondition(void)
{
	return OSDynamicCast(OSSymbol, properties->getObject(errorConditionKey));
}

OSSymbol *
IOPMPowerSource::manufacturer(void)
{
	return OSDynamicCast(OSSymbol, properties->getObject(manufacturerKey));
}

OSSymbol *
IOPMPowerSource::model(void)
{
	return OSDynamicCast(OSSymbol, properties->getObject(modelKey));
}

OSSymbol *
IOPMPowerSource::serial(void)
{
	return OSDynamicCast(OSSymbol, properties->getObject(serialKey));
}

OSDictionary *
IOPMPowerSource::legacyIOBatteryInfo(void)
{
	return OSDynamicCast(OSDictionary, properties->getObject(batteryInfoKey));
}
