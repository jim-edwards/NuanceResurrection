#ifndef NUONMEMORYMANAGER_H
#define NUONMEMORYMANAGER_H

#include "basetypes.h"
#include "MemoryManager.h"

class NuonMemoryManager final
{
public:
  NuonMemoryManager() {}
  ~NuonMemoryManager() {}

  uint32 Alloc(const uint32 requestedBytes, const uint32 requestedAlignment, const uint32 flags);
  void Free(uint32 address);
  void Init();

  //Save states (SaveState.cpp)
  void SaveState(StateWriter &w) const;
  bool LoadState(StateReader &r);

private:
  MemoryManager mainBusMemoryManager;
  MemoryManager otherBusMemoryManager;
};

#endif
