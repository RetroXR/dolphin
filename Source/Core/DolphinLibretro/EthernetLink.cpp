// Copyright 2026 RetroXR
// SPDX-License-Identifier: GPL-2.0-or-later

// A broadband adapter's Ethernet port on the frontend's link bus (Link.cpp), as
// "ethernet" on a shared medium: every console in the session with one is on
// the same hub.
//
// The frames and DHCP live in the adapter (Core/HW/EXI/BBA/LinkBBA.cpp); this is
// only the carriage. One message is one Ethernet frame exactly as it is on the
// wire, broadcast to every other console on the hub.

#include <memory>
#include <utility>

#include <fmt/format.h>

#include "Common/CommonTypes.h"
#include "Core/Host.h"

#include "DolphinLibretro/Link.h"
#include "DolphinLibretro/Log.h"

namespace Libretro
{
namespace
{
class EthernetTransport final : public EthernetLinkTransport
{
public:
  ~EthernetTransport() override { Link::Close(Link::ETHERNET_PORT); }

  unsigned Peers() override { return Link::Peers(Link::ETHERNET_PORT); }

  void Send(const u8* frame, size_t len, u64 tick) override
  {
    Link::Send(Link::ETHERNET_PORT, tick, frame, len);
  }

  bool Receive(u8* frame, size_t* len, u64 now) override
  {
    return Link::Receive(Link::ETHERNET_PORT, now, frame, len, nullptr);
  }
};
}  // namespace
}  // namespace Libretro

std::unique_ptr<EthernetLinkTransport>
Host_CreateEthernetLinkTransport(u64 lead, u64 grain, std::function<void()> on_landing)
{
  if (!Libretro::Link::Open(Libretro::Link::ETHERNET_PORT, lead, grain, std::move(on_landing)))
  {
    Libretro::Log::Warn("BBA link: the frontend has no link bus");
    return nullptr;
  }
  Libretro::Log::Warn(fmt::format("BBA link: port {} on the frontend's bus, a hub",
                                  Libretro::Link::ETHERNET_PORT));
  return std::make_unique<Libretro::EthernetTransport>();
}
