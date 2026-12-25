// Copyright 2026 RetroXR
// SPDX-License-Identifier: GPL-2.0-or-later

// The frontend's link bus: the one place this core talks to it (Link.h).
//
// The clock of every port is the console's own, CoreTiming ticks, so a tick here
// is a tick there and every port stands at the same local tick. In each advance a
// port publishes that tick and its promise, the tick before which its device will
// send nothing (where the console stands plus the device's lead), and asks to run
// no further than the earliest promise of the ports that are cabled, its own
// grain, and the end of the frame. CoreTiming then runs to the grant, where an
// event advances again. Nothing the console does between two advances can reach
// the bus before the promise, so the console runs as far as every peer has
// promised and no further.
//
// In dual core with only Game Boy Advances on the bus, the CPU thread does not
// stop at each grant. A Game Boy Advance sends nothing but the reply to a
// command, so with none on its way nothing can reach the console. The CPU thread
// posts where it stands and runs on, and the thread running retro_run makes the
// same advances, at the same ticks and with the same messages, behind it
// (Follow). The CPU thread waits for those only where a reply is due
// (AwaitGrant), and every advance is made before the frame ends.

#include "DolphinLibretro/Link.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <libretro.h>

#include "Common/ChunkFile.h"
#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/SystemTimers.h"
#include "Core/Host.h"
#include "Core/System.h"
#include "DolphinLibretro/Common/Globals.h"
#include "VideoCommon/Fifo.h"

namespace Libretro::Link
{
namespace
{
constexpr u64 UNBOUNDED = RETRO_LINK_UNBOUNDED;

// Bumped when what DoState writes changes.
constexpr u32 STATE_VERSION = 1;

struct Message
{
  u64 tick = 0;
  std::vector<u8> data;
  // Where the console stood when it sent this: the first advance past it takes it.
  // Not saved, as no message waits for one at a frame edge.
  u64 made = 0;
};

struct Slot
{
  // Set by the device.
  bool wanted = false;
  u64 lead = 1;
  // If set, the lead at each advance, from where the console stands; else `lead`.
  std::function<u64(u64)> lead_at;
  u64 grain = 1;
  std::function<void()> on_landing;

  // The bus's side.
  retro_link_port_t* handle = nullptr;
  bool attached = false;
  unsigned peers = 0;
  u64 safe = 0;
  u64 grant = UNBOUNDED;
  // Received and not yet read, ordered by landing tick.
  std::deque<Message> inbox;
  // Sent by the device and not yet handed to the bus.
  std::vector<Message> outbox;
  // The tick by which the reply to everything sent has landed.
  u64 answered_by = 0;
  // For the log at unload.
  u64 sent = 0;
  u64 received = 0;
};

std::mutex s_mutex;
std::array<Slot, PORT_COUNT> s_slots;

retro_link_interface s_link{};
bool s_have_bus = false;
bool s_probed = false;
// The thread running retro_run: the only one a handed-over link call runs on.
std::atomic<std::thread::id> s_run_thread{};
u64 s_ticks_per_second = 0;

std::array<std::string, PORT_COUNT> s_descs;
std::array<retro_link_port_info, PORT_COUNT> s_infos{};
std::array<const retro_link_port_info*, PORT_COUNT + 1> s_info_list{};

// The frame by time. `active` while a port is attached; `new_edge` until the
// first frame-start event takes the edge from the clock. `edge` is the tick
// the current frame started at and `end` the tick it ends at, `edge + span`.
bool s_active = false;
bool s_new_edge = false;
bool s_ended = false;
// Set in FrameStart, cleared at the frame's end tick: the frame this retro_run owes.
bool s_open = false;
u64 s_span = 0;
u64 s_edge = 0;
u64 s_end = 0;
// Where the bus last saw this console, and the lowest grant of a cabled port.
u64 s_local = 0;
u64 s_grant = UNBOUNDED;

// Whether the CPU thread runs ahead of the bus in this frame. Changes at the
// frame's edges, where only one of the two threads runs.
std::atomic<bool> s_ahead{false};
// How far the CPU thread has run, and the tick of the next advance: the last grant.
std::atomic<u64> s_reached{0};
std::atomic<u64> s_next{0};
// Set while the CPU thread sleeps in AwaitGrant.
std::atomic<bool> s_cpu_sleeps{false};
// The CPU thread's next post, and how many ticks lie between two.
u64 s_post = 0;
u64 s_post_step = 1;

CoreTiming::EventType* s_ev_frame_start = nullptr;
CoreTiming::EventType* s_ev_advance = nullptr;
CoreTiming::EventType* s_ev_frame_end = nullptr;
CoreTiming::EventType* s_ev_landing = nullptr;

// The hand-over from the CPU thread to the one running retro_run, in dual core.
std::mutex s_handover_mutex;
std::condition_variable s_handover_cv;
const std::function<void()>* s_job = nullptr;
bool s_job_done = false;
bool s_shutdown = false;
// Lock-free mirrors of a posted job and its completion, for the spin above.
std::atomic<bool> s_job_posted{false};
std::atomic<bool> s_job_finished{false};
// Advances the CPU thread handed over, and its waits for a reply that was not
// there yet, for the log at unload.
u64 s_handovers = 0;
u64 s_waits = 0;

const char* Protocol(unsigned port)
{
  return port == ETHERNET_PORT ? RETRO_LINK_PROTOCOL_ETHERNET : RETRO_LINK_PROTOCOL_GBA_JOY;
}

// Runs `job` on the thread running retro_run: here, unless this is the CPU thread
// of a dual core machine. That one waits while the GPU loop, which retro_run is
// running, runs the job (Host_LinkService).
void Handover(const std::function<void()>& job)
{
  auto& system = Core::System::GetInstance();
  if (!system.IsDualCoreMode() || !Core::IsCPUThread())
  {
    job();
    return;
  }

  std::unique_lock lock(s_handover_mutex);
  if (s_shutdown)
    return;
  ++s_handovers;
  s_job = &job;
  s_job_done = false;
  // Sequentially consistent, as is the load in Service: Wakeup reads the loop's state
  // next, and past a weaker store it could skip a wake that the loop still needs.
  s_job_posted.store(true);
  lock.unlock();
  system.GetFifo().WakeGpuLoop();
  // Most advances come back within microseconds: wait for that without sleeping,
  // which a wake through the condition variable would cost twice over.
  const auto spin_until = std::chrono::steady_clock::now() + std::chrono::microseconds(200);
  while (!s_job_finished.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() < spin_until)
  {
  }
  lock.lock();
  s_handover_cv.wait(lock, [] { return s_job_done || s_shutdown; });
  s_job_posted.store(false, std::memory_order_relaxed);
  s_job_finished.store(false, std::memory_order_relaxed);
  s_job = nullptr;
}

// On the thread running retro_run, with s_mutex held: what was sent before `before`.
void SendQueued(Slot& slot, u64 before)
{
  auto it = slot.outbox.begin();
  for (; it != slot.outbox.end() && it->made < before; ++it)
  {
    s_link.send_msg(slot.handle, it->tick, RETRO_LINK_BROADCAST, it->data.data(), it->data.size());
    ++slot.sent;
  }
  slot.outbox.erase(slot.outbox.begin(), it);
}

// One advance of every attached port, standing at `local`, asking no further than
// `end`. On the thread running retro_run. With `local == end` it is the frame-end
// publish, which asks for nothing.
void AdvanceAll(u64 local, u64 end)
{
  std::array<retro_link_wait, PORT_COUNT> waits{};
  std::array<retro_link_wait*, PORT_COUNT> wait_ptrs{};
  std::array<unsigned, PORT_COUNT> wait_port{};
  unsigned count = 0;

  {
    std::lock_guard lock(s_mutex);
    // The request: the frame's end, and the promise and grain of every cabled
    // port. A port cabled to nothing is granted everything and bounds nothing.
    u64 request = end;
    // The CPU thread may already have sent what belongs to a later advance.
    const u64 before = s_ahead && local != end ? local : UNBOUNDED;
    for (Slot& slot : s_slots)
    {
      if (!slot.attached)
        continue;
      SendQueued(slot, before);
      const u64 lead = slot.lead_at ? std::max<u64>(slot.lead_at(local), 1) : slot.lead;
      slot.safe = std::max(slot.safe, local + lead);
      // A longer lead asks for longer runs between meetings too.
      const u64 grain = std::max(slot.grain, lead / 2);
      if (slot.peers >= 2)
        request = std::min({request, slot.safe, local + grain});
    }

    for (unsigned port = 0; port < PORT_COUNT; ++port)
    {
      Slot& slot = s_slots[port];
      if (!slot.attached)
        continue;
      retro_link_wait& wait = waits[count];
      wait.handle = slot.handle;
      wait.local_tick = local;
      wait.safe_tick = slot.safe;
      wait.request_tick = std::max(local, std::min(request, slot.safe));
      wait.grant = UNBOUNDED;
      wait.wake_flags = RETRO_LINK_WAKE_NONE;
      wait_ptrs[count] = &wait;
      wait_port[count] = port;
      ++count;
    }
  }

  if (count == 0)
    return;
  if (count == 1)
  {
    waits[0].grant = s_link.advance(waits[0].handle, waits[0].local_tick, waits[0].safe_tick,
                                    waits[0].request_tick, nullptr);
  }
  else
  {
    s_link.advance_multi(wait_ptrs.data(), count);
  }

  std::lock_guard lock(s_mutex);
  std::vector<u8> buf(RETRO_LINK_MAX_PAYLOAD);
  s_grant = UNBOUNDED;
  for (unsigned i = 0; i < count; ++i)
  {
    Slot& slot = s_slots[wait_port[i]];
    slot.grant = waits[i].grant;
    if (slot.grant != UNBOUNDED)
      s_grant = std::min(s_grant, slot.grant);

    // Everything the grant made receivable, whatever it is applied at.
    while (true)
    {
      size_t len = buf.size();
      u64 tick = 0;
      unsigned from = 0;
      if (!s_link.recv_msg(slot.handle, &tick, &from, buf.data(), &len))
        break;
      // A port no device holds any longer still takes its messages off the bus.
      ++slot.received;
      if (slot.wanted)
        slot.inbox.push_back(Message{tick, std::vector<u8>(buf.begin(), buf.begin() + len)});
    }
  }
}

s64 Delay(u64 at)
{
  const u64 now = Core::System::GetInstance().GetCoreTiming().GetTicks();
  return at > now ? static_cast<s64>(at - now) : 0;
}

// On the CPU thread: the next landing a device that is told of it waits for.
void ScheduleLanding()
{
  u64 next = UNBOUNDED;
  {
    std::lock_guard lock(s_mutex);
    for (const Slot& slot : s_slots)
    {
      if (slot.on_landing && !slot.inbox.empty())
        next = std::min(next, slot.inbox.front().tick);
    }
  }
  auto& core_timing = Core::System::GetInstance().GetCoreTiming();
  core_timing.RemoveEvent(s_ev_landing);
  if (next != UNBOUNDED)
    core_timing.ScheduleEvent(Delay(next), s_ev_landing);
}

// On the CPU thread: an advance standing at `local`, then the event at the grant.
void AdvanceFromCPU(u64 local)
{
  u64 end;
  {
    std::lock_guard lock(s_mutex);
    if (!s_active)
      return;
    s_local = local;
    end = s_end;
  }
  const std::function<void()> job = [local, end] { AdvanceAll(local, end); };
  Handover(job);

  u64 grant;
  {
    std::lock_guard lock(s_mutex);
    grant = s_grant;
  }
  if (grant != UNBOUNDED && grant < end)
  {
    if (grant > local)
      Core::System::GetInstance().GetCoreTiming().ScheduleEvent(Delay(grant), s_ev_advance);
    else
      ERROR_LOG_FMT(CORE, "Link: granted {} standing at {}; the console runs on", grant, local);
  }
  ScheduleLanding();
}

// On the CPU thread: tells the other one how far this one has run.
void Post(u64 now)
{
  // Sequentially consistent for the wake, as in Handover.
  s_reached.store(now);
  Core::System::GetInstance().GetFifo().WakeGpuLoop();
}

// On the CPU thread, running ahead: until everything that lands by `tick` is in.
void AwaitGrant(u64 tick)
{
  // A message is received once the grant is past its landing.
  tick = std::min(tick, s_end - 1);
  const auto granted = [tick] { return s_next.load() > tick; };
  if (granted())
    return;

  ++s_waits;
  Post(Core::System::GetInstance().GetCoreTiming().GetTicks());
  // As in Handover: a sleep and a wake cost more than most of these waits.
  const auto spin_until = std::chrono::steady_clock::now() + std::chrono::microseconds(200);
  while (std::chrono::steady_clock::now() < spin_until)
  {
    if (granted())
      return;
  }
  std::unique_lock lock(s_handover_mutex);
  s_cpu_sleeps = true;
  s_handover_cv.wait(lock, [&granted] { return granted() || s_shutdown; });
  s_cpu_sleeps = false;
}

// On the thread running retro_run: the advances the CPU thread has run past.
void Follow()
{
  while (s_ahead && s_next.load() <= s_reached.load())
  {
    u64 local;
    u64 end;
    {
      std::lock_guard lock(s_mutex);
      local = s_next.load();
      end = s_end;
      if (!s_active || local >= end)
        return;
      s_local = local;
    }
    AdvanceAll(local, end);

    u64 grant;
    {
      std::lock_guard lock(s_mutex);
      grant = s_grant;
    }
    if (grant <= local)
    {
      ERROR_LOG_FMT(CORE, "Link: granted {} standing at {}; the console runs on", grant, local);
      grant = UNBOUNDED;
    }
    s_next.store(grant);
    if (s_cpu_sleeps.load())
    {
      {
        std::lock_guard lock(s_handover_mutex);
      }
      s_handover_cv.notify_all();
    }
  }
}

// With s_mutex held, on the CPU thread at a frame's start. A frame on the
// Ethernet comes unasked, so with that port on the bus every grant is met.
bool MayRunAhead(Core::System& system)
{
  if (!system.IsDualCoreMode() || !Core::IsCPUThread() || s_slots[ETHERNET_PORT].attached)
    return false;
  return std::any_of(s_slots.begin(), s_slots.end(),
                     [](const Slot& slot) { return slot.attached && slot.peers >= 2; });
}

void FrameStartCallback(Core::System& system, u64, s64)
{
  u64 local;
  u64 end;
  {
    std::lock_guard lock(s_mutex);
    if (!s_active)
      return;
    if (s_new_edge)
    {
      s_new_edge = false;
      s_edge = system.GetCoreTiming().GetTicks();
    }
    s_end = s_edge + s_span;
    s_ended = false;
    s_grant = UNBOUNDED;
    local = s_edge;
    end = s_end;

    s_next = local;
    s_reached = local;
    s_ahead = MayRunAhead(system);
    if (s_ahead)
    {
      // Posted at the ticks the console would be granted, so that it runs the
      // same slices either way.
      s_post_step = UNBOUNDED;
      for (const Slot& slot : s_slots)
      {
        if (slot.attached && slot.peers >= 2)
          s_post_step = std::min({s_post_step, slot.lead, slot.grain});
      }
      s_post = local + s_post_step;
    }
  }
  system.GetCoreTiming().RemoveEvent(s_ev_advance);
  system.GetCoreTiming().RemoveEvent(s_ev_frame_end);
  system.GetCoreTiming().ScheduleEvent(Delay(end), s_ev_frame_end);
  if (!s_ahead)
  {
    AdvanceFromCPU(local);
    return;
  }
  Post(local);
  if (s_post < end)
    system.GetCoreTiming().ScheduleEvent(Delay(s_post), s_ev_advance);
}

void AdvanceCallback(Core::System& system, u64, s64)
{
  if (s_ahead)
  {
    Post(system.GetCoreTiming().GetTicks());
    s_post += s_post_step;
    if (s_post < s_end)
      system.GetCoreTiming().ScheduleEvent(Delay(s_post), s_ev_advance);
    return;
  }

  u64 local;
  {
    std::lock_guard lock(s_mutex);
    // Past the grant only to finish what was running, which counts as having
    // stopped at the grant.
    local = std::max(s_local, std::min(system.GetCoreTiming().GetTicks(), s_grant));
  }
  AdvanceFromCPU(local);
}

void FrameEndCallback(Core::System& system, u64, s64)
{
  {
    std::lock_guard lock(s_mutex);
    if (!s_active)
      return;
    s_ended = true;
    s_open = false;
    s_edge = s_end;
    s_reached = s_end;
  }
  system.GetCoreTiming().RemoveEvent(s_ev_advance);
  // First thing in the next frame, which starts at this edge.
  system.GetCoreTiming().ScheduleEvent(0, s_ev_frame_start);
  Core::EndFrameByTime(system);
}

void LandingCallback(Core::System& system, u64, s64)
{
  const u64 now = system.GetCoreTiming().GetTicks();
  std::vector<std::function<void()>> due;
  {
    std::lock_guard lock(s_mutex);
    for (const Slot& slot : s_slots)
    {
      if (slot.on_landing && !slot.inbox.empty() && slot.inbox.front().tick <= now)
        due.push_back(slot.on_landing);
    }
  }
  for (const auto& on_landing : due)
    on_landing();
  ScheduleLanding();
}

void ResetSlots()
{
  for (Slot& slot : s_slots)
    slot = Slot{};
  s_active = s_new_edge = s_ended = s_open = false;
  s_span = s_edge = s_end = s_local = 0;
  s_grant = UNBOUNDED;
  s_ahead = false;
}

void DoMessages(PointerWrap& p, std::deque<Message>& messages)
{
  u32 count = static_cast<u32>(messages.size());
  p.Do(count);
  if (p.IsReadMode())
    messages.assign(count, Message{});
  for (Message& message : messages)
  {
    p.Do(message.tick);
    p.Do(message.data);
  }
}
}  // namespace

bool Probe()
{
  if (s_probed || !environ_cb)
    return s_have_bus;
  s_probed = true;
  {
    std::lock_guard lock(s_handover_mutex);
    s_shutdown = false;
  }

  retro_link_interface probe{};
  probe.interface_version = RETRO_LINK_INTERFACE_VERSION;
  s_have_bus = environ_cb(RETRO_ENVIRONMENT_GET_LINK_INTERFACE, &probe) &&
               probe.interface_version >= 1;
  if (s_have_bus)
    s_link = probe;
  return s_have_bus;
}

void DescribePorts()
{
  if (!Probe())
    return;

  auto& system = Core::System::GetInstance();
  s_ticks_per_second = system.GetSystemTimers().GetTicksPerSecond();
  if (!s_ticks_per_second)
    s_ticks_per_second = system.IsWii() ? 729000000u : 486000000u;

  for (unsigned port = 0; port < PORT_COUNT; ++port)
  {
    retro_link_port_info& info = s_infos[port];
    info = {};
    info.port = port;
    info.protocol_id = Protocol(port);
    info.clock_rate = s_ticks_per_second;
    if (port == ETHERNET_PORT)
    {
      s_descs[port] = "Broadband adapter";
      info.max_ports = 0;
      info.flags = RETRO_LINK_PORT_SHARED_MEDIUM;
    }
    else
    {
      s_descs[port] = "Controller port " + std::to_string(port + 1) + " Game Boy Advance cable";
      info.max_ports = 2;
    }
    info.desc = s_descs[port].c_str();
    s_info_list[port] = &info;
  }
  s_info_list[PORT_COUNT] = nullptr;

  // The same call again, with the port list, which governs the attaches to come.
  retro_link_interface probe{};
  probe.interface_version = RETRO_LINK_INTERFACE_VERSION;
  probe.ports = s_info_list.data();
  if (environ_cb(RETRO_ENVIRONMENT_GET_LINK_INTERFACE, &probe) && probe.interface_version >= 1)
    s_link = probe;
  INFO_LOG_FMT(CORE, "Link: the frontend hosts a bus, ports at {} Hz", s_ticks_per_second);
}

bool HasBus()
{
  return s_have_bus;
}

u64 TicksPerSecond()
{
  return s_ticks_per_second;
}

bool Open(unsigned port, u64 lead, u64 grain, std::function<void()> on_landing)
{
  if (!s_have_bus || port >= PORT_COUNT)
    return false;
  std::lock_guard lock(s_mutex);
  Slot& slot = s_slots[port];
  slot.wanted = true;
  slot.lead = std::max<u64>(lead, 1);
  slot.grain = std::max<u64>(grain, 1);
  slot.on_landing = std::move(on_landing);
  return true;
}

void SetLeadFunction(unsigned port, std::function<u64(u64)> lead_at)
{
  if (port >= PORT_COUNT)
    return;
  std::lock_guard lock(s_mutex);
  s_slots[port].lead_at = std::move(lead_at);
}

u64 Promise(unsigned port)
{
  if (port >= PORT_COUNT)
    return 0;
  std::lock_guard lock(s_mutex);
  const Slot& slot = s_slots[port];
  return slot.wanted && slot.attached && slot.peers >= 2 ? slot.safe : 0;
}

void Close(unsigned port)
{
  if (port >= PORT_COUNT)
    return;
  // What it sent before now still goes out.
  if (s_ahead && Core::IsCPUThread())
    AwaitGrant(Core::System::GetInstance().GetCoreTiming().GetTicks());
  std::lock_guard lock(s_mutex);
  Slot& slot = s_slots[port];
  slot.wanted = false;
  slot.on_landing = nullptr;
  slot.lead_at = nullptr;
  slot.inbox.clear();
  slot.outbox.clear();
}

unsigned Peers(unsigned port)
{
  if (port >= PORT_COUNT)
    return 0;
  std::lock_guard lock(s_mutex);
  const Slot& slot = s_slots[port];
  return slot.wanted && slot.attached ? slot.peers : 0;
}

void Send(unsigned port, u64 tick, const u8* data, size_t len, u64 answered_by)
{
  if (port >= PORT_COUNT || len > RETRO_LINK_MAX_PAYLOAD)
    return;
  const u64 now = Core::System::GetInstance().GetCoreTiming().GetTicks();
  std::lock_guard lock(s_mutex);
  Slot& slot = s_slots[port];
  // With nobody at the other end the cable carries nothing.
  if (!slot.wanted || !slot.attached || slot.peers < 2)
    return;
  slot.outbox.push_back(
      Message{std::max(tick, slot.safe), std::vector<u8>(data, data + len), now});
  slot.answered_by = std::max(slot.answered_by, answered_by);
}

bool Receive(unsigned port, u64 now, u8* buf, size_t* len, u64* tick)
{
  if (port >= PORT_COUNT)
    return false;
  // Nothing lands once the last command is answered.
  if (s_ahead)
    AwaitGrant(std::min(now, s_slots[port].answered_by));
  std::lock_guard lock(s_mutex);
  Slot& slot = s_slots[port];
  if (slot.inbox.empty() || slot.inbox.front().tick > now)
    return false;
  const Message& message = slot.inbox.front();
  *len = std::min(*len, message.data.size());
  std::memcpy(buf, message.data.data(), *len);
  if (tick)
    *tick = message.tick;
  slot.inbox.pop_front();
  return true;
}

namespace
{
// Attaches the ports a device holds and detaches the rest, at a frame edge on
// the thread running retro_run, with s_mutex held. True when any is attached.
bool SyncPortsLocked()
{
  bool any = false;
  for (unsigned port = 0; port < PORT_COUNT; ++port)
  {
    Slot& slot = s_slots[port];
    if (slot.wanted && !slot.attached)
    {
      slot.handle = s_link.attach(port, Protocol(port), s_ticks_per_second);
      slot.attached = slot.handle != nullptr;
      slot.safe = 0;
      slot.grant = UNBOUNDED;
      if (slot.attached)
        INFO_LOG_FMT(CORE, "Link: port {} ({}) attached", port, Protocol(port));
      else
        WARN_LOG_FMT(CORE, "Link: the frontend refused port {} ({})", port, Protocol(port));
    }
    else if (!slot.wanted && slot.attached)
    {
      s_link.detach(slot.handle);
      slot.attached = false;
      slot.peers = 0;
      slot.inbox.clear();
      slot.outbox.clear();
      INFO_LOG_FMT(CORE, "Link: port {} ({}) detached", port, Protocol(port));
    }

    if (slot.attached)
    {
      // Membership changes only at a frame edge, so once here is enough.
      unsigned count = 0;
      const unsigned was = slot.peers;
      slot.peers = s_link.peers(slot.handle, &count) >= 0 ? count : 0;
      if (slot.peers != was)
        INFO_LOG_FMT(CORE, "Link: port {} now on a bus of {}", port, slot.peers);
      any = true;
    }
  }
  return any;
}
}  // namespace

void SyncPorts()
{
  if (!s_have_bus)
    return;
  std::lock_guard lock(s_mutex);
  SyncPortsLocked();
}

void FrameStart()
{
  if (!s_have_bus)
    return;
  s_run_thread.store(std::this_thread::get_id(), std::memory_order_relaxed);

  auto& system = Core::System::GetInstance();
  bool start = false;
  {
    std::lock_guard lock(s_mutex);
    const bool any = SyncPortsLocked();
    if (any && !s_active)
    {
      // From here every frame is one field of the console's region long, and
      // stays that long while anything is attached.
      s_active = true;
      s_new_edge = true;
      s_span = retro_get_region() == RETRO_REGION_PAL ? s_ticks_per_second / 50 :
                                                         s_ticks_per_second * 1001 / 60000;
      start = true;
    }
    else if (!any && s_active)
    {
      s_active = false;
    }
  }

  {
    std::lock_guard lock(s_mutex);
    s_open = s_active;
  }
  Core::SetFrameEndByTime(s_active);
  if (start)
    system.GetCoreTiming().ScheduleEvent(0, s_ev_frame_start, 0, CoreTiming::FromThread::ANY);
}

bool FrameOpen()
{
  std::lock_guard lock(s_mutex);
  return s_open;
}

void FrameEnd()
{
  if (!s_have_bus)
    return;
  u64 edge;
  {
    std::lock_guard lock(s_mutex);
    if (!s_active || !s_ended)
      return;
    s_ended = false;
    edge = s_edge;
  }
  // The CPU thread has stopped at the frame's end: make what advances are left.
  Follow();
  // The frame-end publish: every port at the frame's end, asking for nothing.
  AdvanceAll(edge, edge);
  s_ahead = false;
}

void Shutdown()
{
  {
    std::lock_guard lock(s_handover_mutex);
    s_shutdown = true;
  }
  s_handover_cv.notify_all();

  std::lock_guard lock(s_mutex);
  if (s_have_bus)
  {
    for (unsigned port = 0; port < PORT_COUNT; ++port)
    {
      Slot& slot = s_slots[port];
      if (slot.sent || slot.received)
      {
        INFO_LOG_FMT(CORE, "Link: port {} ({}) sent {} messages and received {}", port,
                     Protocol(port), slot.sent, slot.received);
      }
      if (slot.attached)
        s_link.detach(slot.handle);
    }
    if (s_handovers)
      INFO_LOG_FMT(CORE, "Link: {} hand-overs from the CPU thread", s_handovers);
    if (s_waits)
      INFO_LOG_FMT(CORE, "Link: the CPU thread waited for {} replies", s_waits);
  }
  s_handovers = 0;
  s_waits = 0;
  ResetSlots();
  Core::SetFrameEndByTime(false);
  s_have_bus = false;
  s_probed = false;
  s_ticks_per_second = 0;
}

void Service()
{
  // Every turn of the GPU loop asks; most find nothing posted. Only the thread
  // running retro_run runs one: a frontend may run the other consoles of the
  // bus there.
  const bool posted = s_job_posted.load();
  if ((!posted && !s_ahead) ||
      std::this_thread::get_id() != s_run_thread.load(std::memory_order_relaxed))
    return;
  Follow();
  if (!posted)
    return;
  const std::function<void()>* job;
  {
    std::lock_guard lock(s_handover_mutex);
    job = s_job_done ? nullptr : s_job;
  }
  if (!job)
    return;
  (*job)();
  {
    std::lock_guard lock(s_handover_mutex);
    s_job_done = true;
  }
  s_job_finished.store(true, std::memory_order_release);
  s_handover_cv.notify_all();
}

u32 GetStateVersion()
{
  return STATE_VERSION;
}

void DoState(PointerWrap& p)
{
  std::lock_guard lock(s_mutex);
  u32 version = STATE_VERSION;
  p.Do(version);
  if (version != STATE_VERSION)
  {
    p.SetMeasureMode();
    return;
  }

  p.Do(s_active);
  p.Do(s_new_edge);
  p.Do(s_ended);
  p.Do(s_span);
  p.Do(s_edge);
  p.Do(s_end);
  p.Do(s_local);
  p.Do(s_grant);
  for (Slot& slot : s_slots)
  {
    p.Do(slot.safe);
    p.Do(slot.grant);
    DoMessages(p, slot.inbox);
    std::deque<Message> outbox(slot.outbox.begin(), slot.outbox.end());
    DoMessages(p, outbox);
    if (p.IsReadMode())
    {
      slot.outbox.assign(outbox.begin(), outbox.end());
      // A command sent before the edge may still be on its way: none takes this long.
      slot.answered_by = s_edge + s_ticks_per_second / 1000;
    }
  }
}
}  // namespace Libretro::Link

void Host_LinkInit(Core::System& system)
{
  auto& core_timing = system.GetCoreTiming();
  using namespace Libretro::Link;
  s_ev_frame_start = core_timing.RegisterEvent("LinkFrameStart", FrameStartCallback);
  s_ev_advance = core_timing.RegisterEvent("LinkAdvance", AdvanceCallback);
  s_ev_frame_end = core_timing.RegisterEvent("LinkFrameEnd", FrameEndCallback);
  s_ev_landing = core_timing.RegisterEvent("LinkLanding", LandingCallback);
}

void Host_LinkDoState(PointerWrap& p)
{
  Libretro::Link::DoState(p);
}

void Host_LinkService()
{
  Libretro::Link::Service();
}
