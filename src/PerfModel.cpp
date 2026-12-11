#include "PerfModel.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include "Handlers.h"
#include "InstructionCache.h"
#include "mpe.h"
#include "NuonMemoryMap.h"

PerfModel *g_perfModel = nullptr;

// intctl: imaskHw1 and imaskHw2, which the MPE sets while it runs a level 1 or level 2 interrupt
static constexpr uint32 INTCTL_IN_ISR = (1U << 1) | (1U << 5);

bool PerfCacheConfig::FromControlRegister(uint32 value)
{
  ways = ((value >> 8) & 7) + 1;
  waySize = 1024U << ((value >> 4) & 3);
  blockSize = 16U << (value & 3);
  return value != 0;
}

std::string PerfCacheConfig::Describe() const
{
  char buf[96];
  snprintf(buf, sizeof(buf), "{\"ways\": %u, \"way_size\": %u, \"block_size\": %u}", ways, waySize, blockSize);
  return buf;
}

void PerfCache::Configure(const PerfCacheConfig &c)
{
  config = c;
  sets = c.waySize / c.blockSize;
  lines.assign((size_t)c.ways * sets, Line{0, false, false, 0});
  lastHitWay = 0;
}

uint32 PerfCache::Access(uint32 addr, bool write, bool &miss, bool &writeback)
{
  const uint32 block = addr / config.blockSize;
  const uint32 set = block % sets;
  const uint32 tag = block / sets;
  useClock++;
  miss = false;
  writeback = false;

  // The ways are searched one per cycle, starting with the one that hit last
  for (uint32 i = 0; i < config.ways; i++)
  {
    const uint32 way = (lastHitWay + i) % config.ways;
    Line &line = lines[(size_t)way * sets + set];
    if (line.valid && line.tag == tag)
    {
      hits++;
      line.lastUse = useClock;
      line.dirty |= write;
      lastHitWay = way;
      extraWaySearches += i;
      return i;
    }
  }

  // A miss: the least recently used way of the set is refilled
  misses++;
  miss = true;
  uint32 victim = 0;
  for (uint32 way = 1; way < config.ways; way++)
  {
    const Line &a = lines[(size_t)way * sets + set], &b = lines[(size_t)victim * sets + set];
    if (!a.valid || (b.valid && a.lastUse < b.lastUse))
      victim = way;
  }
  Line &line = lines[(size_t)victim * sets + set];
  if (line.valid && line.dirty)
  {
    writeback = true;
    writebacks++;
  }
  line = Line{tag, true, write, useClock};
  lastHitWay = victim;
  extraWaySearches += config.ways - 1;
  return config.ways - 1;
}

PerfModel::PerfModel()
{
  PerfCacheConfig ic, dc;
  ic.FromControlRegister(0x22);  // 1 way of 4 KB, 64-byte blocks
  dc.FromControlRegister(0x201); // 3 ways of 1 KB, 32-byte blocks
  icache.Configure(ic);
  dcache.Configure(dc);
}

std::string PerfModel::SetOption(const std::string &nameValue)
{
  const size_t eq = nameValue.find('=');
  if (eq == std::string::npos)
    return "expected name=value: " + nameValue;
  const std::string name = nameValue.substr(0, eq), value = nameValue.substr(eq + 1);
  const uint32 n = (uint32)strtoul(value.c_str(), nullptr, 0);
  if (name == "mpe" && n < 4) mpeIndex = n;
  else if (name == "icache" || name == "dcache")
  {
    PerfCacheConfig c;
    if (!c.FromControlRegister(value == "hw" ? (name == "icache" ? 0x22 : 0x201) : n))
      return name + ": not a cache configuration";
    (name == "icache" ? icache : dcache).Configure(c);
  }
  else if (name == "main_latency") mainLatency = n;
  else if (name == "system_latency") systemLatency = n;
  else if (name == "main_bytes_per_cycle" && n) mainBytesPerCycle = n;
  else if (name == "system_bytes_per_cycle" && n) systemBytesPerCycle = n;
  else return "unknown perf option " + nameValue;
  return "";
}

static bool Cacheable(uint32 addr)
{
  return addr >= MAIN_BUS_BASE && addr < ROM_BIOS_BASE;
}

uint32 PerfModel::FillCycles(uint32 addr, uint32 bytes) const
{
  if (addr < SYSTEM_BUS_BASE)
    return mainLatency + bytes / mainBytesPerCycle;
  return systemLatency + bytes / systemBytesPerCycle;
}

// The stall cycles of one cacheable data access
uint32 PerfModel::DataAccess(uint32 addr, bool write)
{
  const uint64 now = cycles + packetCycles;
  uint32 stall = 0;
  if (dcacheBusyUntil > now)
    stall = (uint32)(dcacheBusyUntil - now);

  bool miss, writeback;
  stall += dcache.Access(addr, write, miss, writeback);
  if (miss)
  {
    const uint32 block = dcache.config.blockSize;
    uint32 fill = FillCycles(addr, block);
    if (writeback)
      fill += block / (addr < SYSTEM_BUS_BASE ? mainBytesPerCycle : systemBytesPerCycle);
    if (write)
      dcacheBusyUntil = now + stall + fill; // the MPE goes on; the next cacheable access waits
    else
      stall += fill;
  }
  return stall;
}

void PerfModel::BeforePacket(const MPE &mpe, const InstructionCacheEntry &entry)
{
  packetPc = entry.pcexec; // mpe.pcexec already points at the next packet
  packetInIsr = (mpe.intctl & INTCTL_IN_ISR) != 0;
  packetSkipping = mpe.ecuSkipCounter != 0;
  packetHasNopBranch = false;
  packetCycles = 1;
  packetIStall = packetDStall = 0;

  if (!packetInIsr)
    for (const uint32 a : markAddresses)
      if (a == packetPc)
        marks.push_back({a, cycles, packets, instructions, deadCycles, icacheStall, dcacheStall, isrCycles,
          icache.misses, dcache.misses});

  // Instruction fetch: a packet that runs from the cache, in one block or (outside cache mode) two
  if (Cacheable(packetPc))
  {
    uint32 size = entry.pcroute - packetPc;
    if (size == 0 || size > 16)
      size = 2;
    const uint32 block = icache.config.blockSize;
    uint32 stall = 0;
    for (uint32 a = packetPc; ; a = (a / block + 1) * block)
    {
      bool miss, writeback;
      stall += icache.Access(a, false, miss, writeback);
      if (miss)
        stall += FillCycles(a, block);
      if ((a / block) == ((packetPc + size - 1) / block))
        break;
    }
    icacheStall += stall;
    packetIStall += stall;
    packetCycles += stall;
  }

  uint32 ops = 0;
  for (uint32 i = 0; i < entry.nuanceCount; i++)
  {
    const size_t *f = &entry.nuances[FIXED_FIELD(i, 0)];
    uint32 addr = 0;
    bool access = true, write = false;
    switch (entry.handlers[i])
    {
    case Handler_LoadScalarLinear:
    case Handler_LoadByteLinear:
    case Handler_LoadWordLinear:
    case Handler_LoadShortVectorLinear:
    case Handler_LoadVectorLinear:
    case Handler_LoadPixelLinear:
    case Handler_LoadPixelZLinear:
      addr = mpe.regs[f[FIELD_MEM_FROM]];
      break;
    case Handler_StoreScalarLinear:
    case Handler_StoreShortVectorLinear:
    case Handler_StoreVectorLinear:
    case Handler_StorePixelLinear:
    case Handler_StorePixelZLinear:
      addr = mpe.regs[f[FIELD_MEM_TO]];
      write = true;
      break;
    case Handler_BRAAlways_NOP:
    case Handler_BRAConditional_NOP:
    case Handler_JMPAlwaysIndirect_NOP:
    case Handler_JMPConditionalIndirect_NOP:
    case Handler_JSRAlways_NOP:
    case Handler_JSRConditional_NOP:
    case Handler_JSRAlwaysIndirect_NOP:
    case Handler_JSRConditionalIndirect_NOP:
    case Handler_RTI1Conditional_NOP:
    case Handler_RTI2Conditional_NOP:
    case Handler_RTSAlways_NOP:
    case Handler_RTSConditional_NOP:
      packetHasNopBranch = true;
      access = false;
      break;
    default:
      access = false;
      break;
    }
    if (entry.handlers[i] != Handler_ECU_NOP)
      ops++;
    if (access && Cacheable(addr))
    {
      const uint32 stall = DataAccess(addr, write);
      dcacheStall += stall;
      packetDStall += stall;
      packetCycles += stall;
    }
  }
  instructions += ops;
  if (entry.packetInfo & PACKETINFO_NOP)
    nopPackets++;
}

void PerfModel::AfterPacket(const MPE &mpe)
{
  // A taken branch of the nop form leaves its two delay slots empty
  if (packetHasNopBranch && !packetSkipping && mpe.ecuSkipCounter == 1)
  {
    packetCycles += 2;
    deadCycles += 2;
  }
  cycles += packetCycles;
  packets++;
  if (packetInIsr)
    isrCycles += packetCycles;
  if (profile)
  {
    ProfileEntry &e = pcProfile[packetPc];
    e.cycles += packetCycles;
    e.count++;
    e.icacheStall += packetIStall;
    e.dcacheStall += packetDStall;
  }
}

void PerfModel::OtherPacket(const MPE &mpe)
{
  if (!(mpe.intctl & INTCTL_IN_ISR))
    for (const uint32 a : markAddresses)
      if (a == mpe.pcexec)
        marks.push_back({a, cycles, packets, instructions, deadCycles, icacheStall, dcacheStall, isrCycles,
          icache.misses, dcache.misses});
  cycles++;
  packets++;
  otherPackets++;
}

std::string PerfModel::ReportJson() const
{
  std::string s = "{\n";
  char buf[512];
  snprintf(buf, sizeof(buf),
    "    \"mpe\": %u,\n    \"icache\": %s,\n    \"dcache\": %s,\n"
    "    \"main_latency\": %u, \"main_bytes_per_cycle\": %u, \"system_latency\": %u, \"system_bytes_per_cycle\": %u,\n",
    mpeIndex, icache.config.Describe().c_str(), dcache.config.Describe().c_str(),
    mainLatency, mainBytesPerCycle, systemLatency, systemBytesPerCycle);
  s += buf;
  snprintf(buf, sizeof(buf),
    "    \"cycles\": %llu, \"packets\": %llu, \"instructions\": %llu, \"nop_packets\": %llu, \"dead_cycles\": %llu,\n"
    "    \"icache_stall\": %llu, \"dcache_stall\": %llu, \"isr_cycles\": %llu, \"other_packets\": %llu,\n",
    (unsigned long long)cycles, (unsigned long long)packets, (unsigned long long)instructions,
    (unsigned long long)nopPackets, (unsigned long long)deadCycles, (unsigned long long)icacheStall,
    (unsigned long long)dcacheStall, (unsigned long long)isrCycles, (unsigned long long)otherPackets);
  s += buf;
  snprintf(buf, sizeof(buf),
    "    \"icache_hits\": %llu, \"icache_misses\": %llu, \"icache_extra_searches\": %llu,\n"
    "    \"dcache_hits\": %llu, \"dcache_misses\": %llu, \"dcache_writebacks\": %llu, \"dcache_extra_searches\": %llu,\n",
    (unsigned long long)icache.hits, (unsigned long long)icache.misses, (unsigned long long)icache.extraWaySearches,
    (unsigned long long)dcache.hits, (unsigned long long)dcache.misses, (unsigned long long)dcache.writebacks,
    (unsigned long long)dcache.extraWaySearches);
  s += buf;
  s += "    \"marks\": [";
  for (size_t i = 0; i < marks.size(); i++)
  {
    const PerfMark &m = marks[i];
    snprintf(buf, sizeof(buf),
      "%s\n      {\"address\": \"%08X\", \"cycles\": %llu, \"packets\": %llu, \"instructions\": %llu, \"dead_cycles\": %llu, "
      "\"icache_stall\": %llu, \"dcache_stall\": %llu, \"isr_cycles\": %llu, \"icache_misses\": %llu, \"dcache_misses\": %llu}",
      i ? "," : "", m.address, (unsigned long long)m.cycles, (unsigned long long)m.packets,
      (unsigned long long)m.instructions, (unsigned long long)m.deadCycles, (unsigned long long)m.icacheStall,
      (unsigned long long)m.dcacheStall, (unsigned long long)m.isrCycles, (unsigned long long)m.icacheMisses,
      (unsigned long long)m.dcacheMisses);
    s += buf;
  }
  s += marks.empty() ? "]" : "\n    ]";
  if (profile)
  {
    std::vector<std::pair<uint32, ProfileEntry>> sorted(pcProfile.begin(), pcProfile.end());
    std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    s += ",\n    \"profile\": [";
    for (size_t i = 0; i < sorted.size(); i++)
    {
      snprintf(buf, sizeof(buf), "%s[\"%08X\", %llu, %llu, %llu, %llu]", i ? ", " : "", sorted[i].first,
        (unsigned long long)sorted[i].second.cycles, (unsigned long long)sorted[i].second.count,
        (unsigned long long)sorted[i].second.icacheStall, (unsigned long long)sorted[i].second.dcacheStall);
      s += buf;
    }
    s += "]";
  }
  return s + "\n  }";
}
