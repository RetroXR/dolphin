// Copyright 2026 RetroXR
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <functional>

#include "Common/CommonTypes.h"

// The frontend's link bus (RETRO_ENVIRONMENT_GET_LINK_INTERFACE), shared by every
// port this console has: the four controller sockets, where a Game Boy Advance
// cable goes (GBALink.cpp), and the broadband adapter's Ethernet (EthernetLink.cpp).
//
// All the bus's timing lives here. While a port is attached, a retro_run covers
// one fixed span of emulated time, ended by a CoreTiming event rather than by a
// video field. Every port is advanced together: at the start of the span, every
// time the console reaches the grant, and at its end. A device only queues what
// it sends and reads what has landed. Every call to the frontend is made on the
// thread running retro_run; in dual core the CPU thread hands its advances over
// to that thread, which is running the GPU loop (Host_LinkService).
namespace Libretro::Link
{
// Ports 0-3 are the controller sockets, port 4 the broadband adapter.
constexpr unsigned ETHERNET_PORT = 4;
constexpr unsigned PORT_COUNT = 5;

// Asks the frontend for its bus; true when it hosts one. In retro_load_game,
// before the boot.
bool Probe();
// Gives the frontend this console's ports, at this console's clock. In
// retro_load_game, after the boot.
void DescribePorts();
// Whether the frontend hosts a bus for this instance.
bool HasBus();
// This console's ticks per second, the clock of every port.
u64 TicksPerSecond();

// A device opens its port, from the CPU thread. `lead` is how far ahead of where
// the console stands it promises to send nothing, `grain` how far it asks to run
// at each meeting, both in ticks. `on_landing`, if set, is called on the CPU
// thread at the landing tick of a message; without it the device reads when it
// needs. The port joins the bus at the next frame edge.
bool Open(unsigned port, u64 lead, u64 grain, std::function<void()> on_landing);
void Close(unsigned port);
// Ports on the bus, this one included; 0 when it is cabled to nothing.
unsigned Peers(unsigned port);
// Queued, and sent at the next meeting; a tick below the promise is raised to it.
void Send(unsigned port, u64 tick, const u8* data, size_t len);
// The next message that has landed by `now`. `len` is the buffer's size on the
// way in and the message's on the way out; a longer message is cut short.
bool Receive(unsigned port, u64 now, u8* buf, size_t* len, u64* tick);

// Attaches and detaches now, at a frame edge outside retro_run: a cable plugged
// in through retro_set_controller_port_device is on the bus before the next
// frame.
void SyncPorts();

// In retro_run, around the frame: attaches and detaches at the frame edge, and
// makes the frame-end publish.
void FrameStart();
void FrameEnd();
// Whether this retro_run's frame on the bus has yet to reach its end tick.
bool FrameOpen();

// retro_unload_game and retro_deinit: every port off the bus.
void Shutdown();
}  // namespace Libretro::Link

struct retro_link_interface;

namespace Libretro
{
// The frontend's bus, or nullptr when it has none, for the broadband adapter,
// which still meets the bus on its own (EthernetLink.cpp).
const retro_link_interface* GetLinkInterface();
// Takes every broadband adapter off the bus (EthernetLink.cpp).
void DetachEthernetLinks();

// A Game Boy Advance cable plugged into controller port `port` (0-3), or pulled
// out (GBALink.cpp). Outside retro_run, on its thread.
void PlugGBALink(unsigned port, bool plugged);
// At load: every controller port set to a Game Boy Advance cable, plugged.
void PlugConfiguredGBALinks();
}  // namespace Libretro
