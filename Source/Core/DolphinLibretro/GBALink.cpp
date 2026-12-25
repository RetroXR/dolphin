// Copyright 2026 RetroXR
// SPDX-License-Identifier: GPL-2.0-or-later

// A GameCube's serial port reaching a Game Boy Advance the frontend is also
// running, over a bus the frontend hosts (Link.cpp), as "gba-joy".
//
// Dolphin has always been able to talk to an external mGBA, over a pair of TCP
// sockets: one carrying JOY bus commands and replies, the other carrying a time
// slice, because TCP has no shared clock. On the bus the console runs no further
// than the Game Boy Advance has promised, so the second socket has nothing to
// carry and the first becomes a queue.
//
// The payload is what went down the socket: a command byte, and four more for a
// write, and back what mGBA's JOY bus code produces.
//
// The times are PROTOCOLS.md's for gba-joy. A command reaches the Game Boy
// Advance once it has crossed the wire, its bytes at 200000 bit/s and a 6.5 us
// stop bit, each term rounded down on its own: 22599 ticks after the transfer
// starts for one byte at 486 MHz. It is stamped there, and so the console
// promises to send nothing within that of where it stands. mGBA stamps its reply
// where it has finished sending it, which is before Dolphin's transfer time is
// up: the reply has landed when the serial interface reads it.

#include <algorithm>
#include <cstring>
#include <memory>

#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "Common/Logging/Log.h"
#include "Core/Config/MainSettings.h"
#include "Core/HW/SI/SI_Device.h"
#include "Core/Host.h"

#include "DolphinLibretro/Link.h"

namespace Libretro
{
namespace
{
// The GameCube's side of the JOY bus (SI_Device.cpp).
constexpr u64 GC_BITS_PER_SECOND = 200000;
constexpr u64 GC_STOP_BIT_NS = 6500;

// Ticks for `len` bytes from the GameCube and its stop bit to cross the wire.
u64 WireTicks(u64 ticks_per_second, size_t len)
{
  return len * 8 * ticks_per_second / GC_BITS_PER_SECOND +
         GC_STOP_BIT_NS * ticks_per_second / 1000000000;
}

// The Game Boy Advance's side, on its own clock.
constexpr u64 GBA_CYCLES_PER_SECOND = 16777216;
constexpr u64 GBA_BITS_PER_SECOND = 250000;
constexpr u64 GBA_STOP_BIT_NS = 14000;

// Ticks after a command lands by which its reply has. The bus rounds a landing up
// to the receiver's clock, on the way there and on the way back: two cycles cover it.
u64 ReplyTicks(u64 ticks_per_second, u8 command)
{
  u64 len = 0;
  switch (command)
  {
  case 0xFF:  // RESET
  case 0x00:  // STATUS
    len = 3;
    break;
  case 0x14:  // READ
    len = 5;
    break;
  default:  // WRITE; any other gets an empty one, as late as a byte would be.
    len = 1;
    break;
  }
  const u64 cycles = len * 8 * GBA_CYCLES_PER_SECOND / GBA_BITS_PER_SECOND +
                     GBA_STOP_BIT_NS * GBA_CYCLES_PER_SECOND / 1000000000;
  return (cycles + 2) * ticks_per_second / GBA_CYCLES_PER_SECOND + 1;
}

// Message kinds, matching mGBA's sio_netlink.c byte for byte. Its enum reads
//
//     NL_MODE = 1, NL_XFER_START, NL_XFER_DATA, NL_LINES, NL_STATE_ACK,
//     NL_JOY_CMD, NL_JOY_REPLY
//
// so the GameCube's two are 6 and 7. mGBA appends new kinds; one inserted
// before these would renumber them and break this file only.
//
// A message is 12 bytes: the kind at 0; a command byte at 4 and a write's four
// bytes at 5; a reply's length at 4 and its bytes from 5.
constexpr size_t MSG_SIZE = 12;
constexpr u8 NL_JOY_CMD = 6;
constexpr u8 NL_JOY_REPLY = 7;

// Reads of a reply, for the log at unload: one found, and none landed by then.
u64 s_replies = 0;
u64 s_missing = 0;

class Transport final : public GBALinkTransport
{
public:
  Transport(unsigned port, u64 ticks_per_second)
      : m_port(port), m_ticks_per_second(ticks_per_second)
  {
  }

  ~Transport() override
  {
    INFO_LOG_FMT(CORE, "GBA link: controller port {} off; {} replies read, {} missing",
                 m_port + 1, s_replies, s_missing);
    Link::Close(m_port);
  }

  bool Connected() override { return Link::Peers(m_port) >= 2; }

  void Send(const u8* data, size_t len, u64 ticks) override
  {
    u8 msg[MSG_SIZE] = {};
    msg[0] = NL_JOY_CMD;
    msg[4] = data[0];
    if (len > 1)
      std::memcpy(&msg[5], &data[1], std::min<size_t>(len - 1, 4));
    const u64 landing = ticks + WireTicks(m_ticks_per_second, len);
    Link::Send(m_port, landing, msg, sizeof(msg),
               landing + ReplyTicks(m_ticks_per_second, data[0]));
  }

  int Receive(u8* data, u8 bytes, u64 ticks) override
  {
    u8 msg[MSG_SIZE];
    size_t len = sizeof(msg);
    while (Link::Receive(m_port, ticks, msg, &len, nullptr))
    {
      if (len == MSG_SIZE && msg[0] == NL_JOY_REPLY)
      {
        const u8 got = std::min<u8>(msg[4], 5);
        const u8 want = std::min<u8>(bytes, got);
        std::memcpy(data, &msg[5], want);
        ++s_replies;
        return want;
      }
      len = sizeof(msg);
    }
    ++s_missing;
    return 0;
  }

  void Flush(u64 ticks) override
  {
    // What landed before the transfer starts; a reply landing at its start is
    // still this transfer's.
    if (ticks == 0)
      return;
    u8 msg[MSG_SIZE];
    size_t len = sizeof(msg);
    while (Link::Receive(m_port, ticks - 1, msg, &len, nullptr))
      len = sizeof(msg);
  }

private:
  unsigned m_port;
  u64 m_ticks_per_second;
};
}  // namespace

void PlugGBALink(unsigned port, bool plugged)
{
  // Not before the boot has settled the clock (Boot.cpp plugs them then).
  if (!Link::HasBus() || !Link::TicksPerSecond() || port >= Link::ETHERNET_PORT)
    return;
  if (plugged)
  {
    const u64 lead = WireTicks(Link::TicksPerSecond(), 1);
    Link::Open(port, lead, lead, nullptr);
  }
  else
  {
    Link::Close(port);
  }
  Link::SyncPorts();
}

void PlugConfiguredGBALinks()
{
  for (unsigned port = 0; port < Link::ETHERNET_PORT; ++port)
  {
    if (Config::Get(Config::GetInfoForSIDevice(static_cast<int>(port))) ==
        SerialInterface::SIDEVICE_GC_GBA)
    {
      PlugGBALink(port, true);
    }
  }
}
}  // namespace Libretro

std::unique_ptr<GBALinkTransport> Host_CreateGBALinkTransport(int device_number)
{
  if (!Libretro::Link::HasBus() || device_number < 0 ||
      device_number >= static_cast<int>(Libretro::Link::ETHERNET_PORT))
  {
    return nullptr;
  }

  const unsigned port = static_cast<unsigned>(device_number);
  const u64 ticks_per_second = Libretro::Link::TicksPerSecond();
  // No transfer starts before where the console stands, so no command lands
  // sooner than one byte's crossing past it.
  const u64 lead = Libretro::WireTicks(ticks_per_second, 1);
  if (!Libretro::Link::Open(port, lead, lead, nullptr))
    return nullptr;

  INFO_LOG_FMT(SERIALINTERFACE, "GBA link: controller port {} on the frontend's bus",
               device_number + 1);
  return std::make_unique<Libretro::Transport>(port, ticks_per_second);
}
