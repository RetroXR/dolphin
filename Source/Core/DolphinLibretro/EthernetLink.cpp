// Copyright 2026 RetroXR
// SPDX-License-Identifier: GPL-2.0-or-later

// A broadband adapter's Ethernet port on the frontend's link bus (Link.cpp), as
// "ethernet" on a shared medium: every console in the session with one is on
// the same hub.
//
// The frames and DHCP live in the adapter (Core/HW/EXI/BBA/LinkBBA.cpp); this is
// only the carriage. One message is one Ethernet frame exactly as it is on the
// wire, broadcast to every other console on the hub.

#include <algorithm>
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
// After IDLE_MS with nothing sent, the adapter promises IDLE_LEAD_MS ahead
// instead of its lead; the bus raises a frame sent then to the promise.
constexpr u64 IDLE_MS = 4;
constexpr u64 IDLE_LEAD_MS = 4;

class EthernetTransport final : public EthernetLinkTransport
{
public:
  EthernetTransport(u64 lead, u64 ticks_per_second)
      : m_lead(lead), m_idle_lead(std::max(lead, ticks_per_second * IDLE_LEAD_MS / 1000)),
        m_idle_after(ticks_per_second * IDLE_MS / 1000)
  {
    Link::SetLeadFunction(Link::ETHERNET_PORT, [this](u64 local) {
      return m_sent && local < m_last_send + m_idle_after ? m_lead : m_idle_lead;
    });
  }

  ~EthernetTransport() override { Link::Close(Link::ETHERNET_PORT); }

  unsigned Peers() override { return Link::Peers(Link::ETHERNET_PORT); }

  void Send(const u8* frame, size_t len, u64 tick) override
  {
    m_sent = true;
    m_last_send = tick;
    Link::Send(Link::ETHERNET_PORT, tick, frame, len);
  }

  bool Receive(u8* frame, size_t* len, u64 now) override
  {
    return Link::Receive(Link::ETHERNET_PORT, now, frame, len, nullptr);
  }

private:
  u64 m_lead;
  u64 m_idle_lead;
  u64 m_idle_after;
  bool m_sent = false;
  u64 m_last_send = 0;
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
  return std::make_unique<Libretro::EthernetTransport>(lead, Libretro::Link::TicksPerSecond());
}
