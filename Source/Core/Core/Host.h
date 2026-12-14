// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"

// Host - defines an interface for the emulator core to communicate back to the
// OS-specific layer
//
// The emulator core is abstracted from the OS using 2 interfaces:
// Common and Host.
//
// Common simply provides OS-neutral implementations of things like threads, mutexes,
// INI file manipulation, memory mapping, etc.
//
// Host is an abstract interface for communicating things back to the host. The emulator
// core is treated as a library, not as a main program, because it is far easier to
// write GUI interfaces that control things than to squash GUI into some model that wasn't
// designed for it.
//
// The host can be just a command line app that opens a window, or a full blown debugger
// interface.

namespace HW::GBA
{
class Core;
}  // namespace HW::GBA

class GBAHostInterface
{
public:
  virtual ~GBAHostInterface() = default;
  virtual void GameChanged() = 0;
  virtual void FrameEnded(std::span<const u32> video_buffer) = 0;
};

// A way for a GameCube's serial port to reach a Game Boy Advance that is NOT
// inside this process's emulation -- a separate emulator the frontend is also
// running, sharing a bus the frontend hosts.
//
// Dolphin has always been able to do this over a pair of TCP sockets, which is
// what GBASockServer speaks. A socket has no shared clock, so one end sends the
// other a time slice. A frontend running both emulators has a clock both are on:
// it runs this GameCube no further than the Game Boy Advance has promised, so a
// reply is on hand when the transfer time is up, and nothing has to wait.
//
// Returns nullptr in frontends that have no such bus, which is all of them
// except libretro; those keep the sockets.
class GBALinkTransport
{
public:
  virtual ~GBALinkTransport() = default;

  // Whether anything is on the other end. False makes the device behave exactly
  // as an unplugged socket does.
  virtual bool Connected() = 0;

  // A command, `len` bytes, the GameCube starts sending at `ticks`.
  virtual void Send(const u8* data, size_t len, u64 ticks) = 0;
  // The reply that has landed by `ticks`, if any; the number of bytes copied.
  virtual int Receive(u8* data, u8 bytes, u64 ticks) = 0;
  // Throws away whatever landed before `ticks`, when a transfer starts there.
  virtual void Flush(u64 ticks) = 0;
};

std::unique_ptr<GBALinkTransport> Host_CreateGBALinkTransport(int device_number);

// The broadband adapter's Ethernet port, cabled to other consoles the frontend
// is also running, on a bus the frontend hosts. The far end is a hub: every
// frame goes to every other console on it, and each adapter keeps what is
// addressed to it.
//
// What crosses is one Ethernet frame per message, exactly as it is on the wire.
// What the bus adds is a clock: every frame is stamped with the moment it lands,
// in this console's ticks, and a console runs only as far as every other one
// has promised not to send anything before. So consoles hear each other at the
// same emulated moments however the host's threads happen to run.
//
// Returns nullptr in frontends that have no such bus, which is all of them
// except libretro.
class EthernetLinkTransport
{
public:
  virtual ~EthernetLinkTransport() = default;

  // Consoles on the cable, this one included. Below two there is nobody at the
  // far end, and a frame sent goes nowhere.
  virtual unsigned Peers() = 0;

  // Sent no earlier than the promise, `lead` ticks past where the console stood
  // at the last meeting with the cable.
  virtual void Send(const u8* frame, size_t len, u64 tick) = 0;

  // The next frame off the cable that has landed by `now`, oldest first. `len`
  // is the buffer's size on the way in and the frame's on the way out.
  virtual bool Receive(u8* frame, size_t* len, u64 now) = 0;
};

// `lead`: how far ahead of where it stands the console promises to send
// nothing; `grain`: how far it runs between meetings with the cable, in ticks.
// `on_landing` is called on the CPU thread when a frame lands.
std::unique_ptr<EthernetLinkTransport>
Host_CreateEthernetLinkTransport(u64 lead, u64 grain, std::function<void()> on_landing);

#ifdef __LIBRETRO__
class PointerWrap;
namespace Core
{
class System;
}
// The frontend's link bus, for the libretro core only. Init registers its timing
// events (HW::Init), DoState saves what it holds (HW::DoState), and Service runs
// the link calls the CPU thread hands over to the thread running retro_run, from
// the GPU loop in dual core.
void Host_LinkInit(Core::System& system);
void Host_LinkDoState(PointerWrap& p);
void Host_LinkService();
#endif

enum class HostMessageID
{
  // Begin at 10 in case there is already messages with wParam = 0, 1, 2 and so on
  WMUserStop = 10,
  WMUserJobDispatch,
};

std::vector<std::string> Host_GetPreferredLocales();
bool Host_UIBlocksControllerState();
bool Host_RendererHasFocus();
bool Host_RendererHasFullFocus();
bool Host_RendererIsFullscreen();
bool Host_TASInputHasFocus();

void Host_Message(HostMessageID id);
void Host_PPCSymbolsChanged();
void Host_PPCBreakpointsChanged();
void Host_RequestRenderWindowSize(int width, int height);
void Host_UpdateDisasmDialog();
void Host_JitCacheInvalidation();
void Host_JitProfileDataWiped();
void Host_UpdateTitle(const std::string& title);
void Host_YieldToUI();
void Host_TitleChanged();

void Host_UpdateDiscordClientID(const std::string& client_id = {});
bool Host_UpdateDiscordPresenceRaw(const std::string& details = {}, const std::string& state = {},
                                   const std::string& large_image_key = {},
                                   const std::string& large_image_text = {},
                                   const std::string& small_image_key = {},
                                   const std::string& small_image_text = {},
                                   const int64_t start_timestamp = 0,
                                   const int64_t end_timestamp = 0, const int party_size = 0,
                                   const int party_max = 0);

std::unique_ptr<GBAHostInterface> Host_CreateGBAHost(std::weak_ptr<HW::GBA::Core> core);
