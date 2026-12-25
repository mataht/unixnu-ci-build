// SPDX-License-Identifier: BSD-2-Clause-Patent
// The power parent of a device. IOPlatformExpert::PMRegisterDevice makes every device a child of the root domain and leaves anything
// better to the platform. USB needs better: AppleUSBHostPort holds itself on while it is empty and gives that request up once a device
// exists, because the device, its power child, then asks for power. With all of them side by side below the root domain the request
// never reaches the port. It went to sleep right after the first descriptor and every later transfer to the device failed.
// Host-tested by Test/power-tree-host.cpp.
#ifndef ARMDT_POWER_TREE_H
#define ARMDT_POWER_TREE_H

// Makes the device a power child of its nearest provider that takes part in power management, when it belongs to an xHCI controller.
// Returns false when the caller has to use the root domain: every other device, and one with no such provider.
template <class Service>
bool
armdt_attach_power_child (Service *nub, Service *device)
{
  bool usbHost = device->metaCast ("AppleUSBXHCI") != nullptr;
  for (Service *s = nub; s != nullptr && !usbHost; s = s->getProvider ()) {
    usbHost = s->metaCast ("AppleUSBXHCI") != nullptr;
  }
  if (!usbHost) {
    return false;
  }
  for (Service *s = nub; s != nullptr; s = s->getProvider ()) {
    if (s->addPowerChild (device) == 0) {           // fails for a service that is not power managed
      return true;
    }
  }
  return false;
}
#endif
