// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests of ArmDTPowerTree.h: which power parent a device gets, and what that means for a USB port. The port model follows
// AppleUSBHostPort as observed on hardware: it holds itself on while it is empty and gives that request up once a device exists, because
// the device below it then asks for power.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "../ArmDTPowerTree.h"

static unsigned checks;
#define CHECK(v) do {++checks; if (!(v)) {std::fprintf (stderr, "FAIL %d: %s\n", __LINE__, #v); std::exit (1);}} while (0)

struct Service {
  const char *kind;
  Service *provider;
  bool powerManaged;
  std::vector<Service *> powerChildren;
  int own = 0;                                      // the state its own driver asks for
  Service (const char *k, Service *p, bool pm) : kind (k), provider (p), powerManaged (pm) {}
  Service *getProvider () const {return provider;}
  const Service *metaCast (const char *name) const {return std::strcmp (kind, name) ? nullptr : this;}
  int addPowerChild (Service *child)
  {
    if (!powerManaged || !child->powerManaged) return -1;
    powerChildren.push_back (child);
    return 0;
  }
  // IOPM: the highest state its driver or any power child asks for.
  int state () const
  {
    int wanted = own;
    for (const Service *c : powerChildren) if (c->state () && wanted < 3) wanted = 3;
    return wanted;
  }
};

struct Platform {
  Service root {"IOPMrootDomain", nullptr, true};
  void registerDevice (Service *nub, Service *device)
  {
    if (!armdt_attach_power_child (nub, device)) root.addPowerChild (device);
  }
};

// platform expert > host nub > xHCI > root port > hub device > hub driver (no power management) > hub port > device > class driver
struct Tree {
  Platform platform;
  Service expert {"ArmDTPlatform", nullptr, false};
  Service nub {"QcomDwc3Nub", &expert, true};
  Service host {"AppleUSBXHCI", &nub, true};
  Service rootPort {"AppleUSBHostPort", &host, true};
  Service hub {"IOUSBHostDevice", &rootPort, true};
  Service hubDriver {"AppleUSBHub", &hub, false};
  Service hubPort {"AppleUSBHostPort", &hubDriver, true};
  Service disk {"IOUSBHostDevice", &hubPort, true};
  Service storage {"IOUSBMassStorageDriver", &disk, true};
  Service button {"ButtonDriver", &expert, true};
  Tree ()
  {
    platform.registerDevice (&expert, &nub);
    platform.registerDevice (&nub, &host);
    platform.registerDevice (&host, &rootPort);
    platform.registerDevice (&rootPort, &hub);
    platform.registerDevice (&hubDriver, &hubPort);
    platform.registerDevice (&hubPort, &disk);
    platform.registerDevice (&disk, &storage);
    platform.registerDevice (&expert, &button);
  }
};

static bool has (const Service &parent, const Service &child)
{
  for (const Service *c : parent.powerChildren) if (c == &child) return true;
  return false;
}

// The failure behind a hub: the disk appears, the port gives up its own request, and nothing else keeps it on.
static void port_with_a_device_stays_on ()
{
  Tree t;
  t.hubPort.own = 3;                                // empty port, holds itself on
  CHECK (t.hubPort.state () == 3);
  t.disk.own = 2;                                   // the device exists and wants to be on
  t.hubPort.own = 0;                                // the port leaves the decision to it
  CHECK (t.hubPort.state () == 3);
  t.hub.own = 2;
  t.rootPort.own = 0;
  CHECK (t.rootPort.state () == 3);
  t.disk.own = 0;                                   // an idle device still lets its port sleep
  CHECK (t.hubPort.state () == 0);
}

static void parents_follow_the_hardware ()
{
  Tree t;
  CHECK (has (t.nub, t.host));
  CHECK (has (t.host, t.rootPort));
  CHECK (has (t.rootPort, t.hub));
  CHECK (has (t.hub, t.hubPort));                   // past the hub driver, which is not power managed
  CHECK (has (t.hubPort, t.disk));
  CHECK (has (t.disk, t.storage));
}

static void other_devices_stay_at_the_root ()
{
  Tree t;
  CHECK (has (t.platform.root, t.nub));
  CHECK (has (t.platform.root, t.button));
  CHECK (t.platform.root.powerChildren.size () == 2);
  Service camera {"ShengVirtualUvcController", &t.expert, true}, port {"AppleUSBHostPort", &camera, true};
  t.platform.registerDevice (&camera, &port);
  CHECK (has (t.platform.root, port));              // a software controller keeps the flat arrangement
}

static void missing_links_fall_back ()
{
  Platform p;
  Service host {"AppleUSBXHCI", nullptr, true};
  p.registerDevice (nullptr, &host);
  CHECK (has (p.root, host));
  Service bare {"AppleUSBXHCI", nullptr, false}, port {"AppleUSBHostPort", &bare, true};
  p.registerDevice (&bare, &port);                  // nothing above takes part in power management
  CHECK (has (p.root, port));
}

int main ()
{
  port_with_a_device_stays_on ();
  parents_follow_the_hardware ();
  other_devices_stay_at_the_root ();
  missing_links_fall_back ();
  std::printf ("PASS power tree: %u checks\n", checks);
}
