// PerfModel: an optional cycle model for one MPE, for measuring the code compilers produce.
//
// Nuance runs a packet per step and counts one cycle for each. The hardware spends more than that
// in a few places that matter for compiled code, and this model adds them, for the interpreted
// packets of one MPE:
//
// - A taken branch, jump, call or return with the nop form has two dead cycles (the delay slots
//   of the other forms are ordinary packets).
// - Code and data outside the MPE's local memory go through its instruction and data caches. Each
//   cache is laid out by its control register (ways, way size, block size), as the BIOS leaves it
//   on a player unless the program changes it. The caches are pseudo-associative: the ways of a set
//   are searched one per cycle, starting with the way of the last hit. A miss fills the block from
//   the bus it lives on (Main Bus at $40000000, System Bus at $80000000), and a dirty data block is
//   written back first. A store that misses does not stall by itself, but the next cacheable data
//   access waits until its fill is done.
//
// Packets an interrupt runs are counted apart. The latencies are estimates calibrated against loads
// timed on a Samsung N501 (about 48 extra cycles for a 32-byte block from the Main Bus, 74 from the
// System Bus); see the nuon-probe results. Local memory, registers and DMA are free.

#ifndef PERFMODEL_H
#define PERFMODEL_H

#include <string>
#include <unordered_map>
#include <vector>
#include "basetypes.h"

class MPE;
class InstructionCacheEntry;

struct PerfCacheConfig
{
  uint32 ways = 1;
  uint32 waySize = 4096;
  uint32 blockSize = 64;

  // From an icachectl/dcachectl value: returns false if it does not describe a cache
  bool FromControlRegister(uint32 value);
  std::string Describe() const;
};

class PerfCache
{
public:
  void Configure(const PerfCacheConfig &config);
  // Looks addr up and fills its block on a miss. Returns the extra cycles of the lookup itself (ways
  // searched after the first); *miss tells whether the block had to be filled, *writeback whether a
  // dirty block was evicted for it.
  uint32 Access(uint32 addr, bool write, bool &miss, bool &writeback);

  PerfCacheConfig config;
  uint64 hits = 0, misses = 0, writebacks = 0, extraWaySearches = 0;

private:
  uint32 sets = 0;
  uint32 lastHitWay = 0;
  uint64 useClock = 0;
  struct Line { uint32 tag; bool valid; bool dirty; uint64 lastUse; };
  std::vector<Line> lines; // [way * sets + set]
};

struct PerfMark
{
  uint32 address;
  uint64 cycles, packets, instructions, deadCycles, icacheStall, dcacheStall, isrCycles;
  uint64 icacheMisses, dcacheMisses;
};

class PerfModel
{
public:
  PerfModel();

  // Options as name=value: mpe, icache/dcache (a control register value, or "hw" for what the
  // hardware's BIOS sets up: icachectl $22, dcachectl $201), main_latency, system_latency (cycles
  // before the first byte), main_bytes_per_cycle, system_bytes_per_cycle. Returns an error or "".
  std::string SetOption(const std::string &nameValue);

  void AddMark(uint32 address) { markAddresses.push_back(address); }
  void SetProfile(bool on) { profile = on; }

  // Called by the MPE for each packet it interprets, before and after running it
  void BeforePacket(const MPE &mpe, const InstructionCacheEntry &entry);
  void AfterPacket(const MPE &mpe);
  // Packets that are not interpreted (BIOS and PE handlers): one cycle each, counted apart
  void OtherPacket(const MPE &mpe);

  std::string ReportJson() const;

  uint32 mpeIndex = 3;
  PerfCache icache, dcache;

private:
  uint32 FillCycles(uint32 addr, uint32 bytes) const;
  uint32 DataAccess(uint32 addr, bool write);

  uint32 mainLatency = 32, systemLatency = 42;
  uint32 mainBytesPerCycle = 2, systemBytesPerCycle = 1;

  bool profile = false;
  std::vector<uint32> markAddresses;
  std::vector<PerfMark> marks;

  uint64 cycles = 0, packets = 0, instructions = 0, nopPackets = 0, deadCycles = 0;
  uint64 icacheStall = 0, dcacheStall = 0, isrCycles = 0, otherPackets = 0;
  uint64 dcacheBusyUntil = 0;

  // The packet in flight between BeforePacket and AfterPacket
  uint32 packetPc = 0;
  uint32 packetCycles = 0, packetIStall = 0, packetDStall = 0;
  bool packetHasNopBranch = false;
  bool packetSkipping = false;
  bool packetInIsr = false;

  struct ProfileEntry { uint64 cycles, count, icacheStall, dcacheStall; };
  std::unordered_map<uint32, ProfileEntry> pcProfile;
};

extern PerfModel *g_perfModel;

#endif
