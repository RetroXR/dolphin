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
// to that thread, which is running the GPU loop (Host_LinkService), or, with only
// Game Boy Advances on the bus, leaves them to it and runs on (Link.cpp).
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
// The device's lead at each advance, from where the console stands, in place of
// the fixed one Open gave. Called on the thread making the advance, which the
// device's thread waits on; it must not call into Link. The promise is never
// lowered whatever it returns.
void SetLeadFunction(unsigned port, std::function<u64(u64 local)> lead_at);
// The promise the port last published: it sends nothing stamped before it. 0
// when the port is cabled to nothing.
u64 Promise(unsigned port);
// Ports on the bus, this one included; 0 when it is cabled to nothing.
unsigned Peers(unsigned port);
// Queued, and sent at the next meeting; a tick below the promise is raised to it.
// `answered_by` is, on a controller socket, the tick by which its reply has landed.
void Send(unsigned port, u64 tick, const u8* data, size_t len, u64 answered_by = 0);
// The next message that has landed by `now`. `len` is the buffer's size on the
// way in and the message's on the way out; a longer message is cut short.
bool Receive(unsigned port, u64 now, u8* buf, size_t* len, u64* tick);

// Attaches and detaches now, at a frame edge outside retro_run: a cable plugged
// in through retro_set_controller_port_device is on the bus before the next
// frame.
void SyncPorts();

// The version of what a state holds of the link.
u32 GetStateVersion();

// In retro_run, around the frame: attaches and detaches at the frame edge, and
// makes the frame-end publish.
void FrameStart();
void FrameEnd();
// Whether this retro_run's frame on the bus has yet to reach its end tick.
bool FrameOpen();

// retro_unload_game and retro_deinit: every port off the bus.
void Shutdown();
}  // namespace Libretro::Link

namespace Libretro
{
// A Game Boy Advance cable plugged into controller port `port` (0-3), or pulled
// out (GBALink.cpp). Outside retro_run, on its thread.
void PlugGBALink(unsigned port, bool plugged);
// At load: every controller port set to a Game Boy Advance cable, plugged.
void PlugConfiguredGBALinks();
}  // namespace Libretro
