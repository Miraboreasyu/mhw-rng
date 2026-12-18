#include "hook.h"

#include "mhw_hook/detour.h"

#include <cstdio>

namespace hook {
namespace {

mhw_hook::DetourEngine g_engine;

} // namespace

bool InitArena(std::uintptr_t lo, std::uintptr_t hi) {
    return g_engine.Init(lo, hi, mhw_hook::DetourEngine::kDefaultPoolPages);
}

std::uintptr_t ArenaBase() {
    return g_engine.ArenaBase();
}

void ResetUnsealed() {
    g_engine.ResetUnsealedBatch();
}

bool PrepareDetour(std::uintptr_t site,
                   std::size_t prologueLen,
                   void* detourFn,
                   void** outOrigTrampoline,
                   const std::uint8_t* expectedPrologue) {
    return g_engine.PrepareBatch(
        site, prologueLen, detourFn, outOrigTrampoline, expectedPrologue, /*require8ByteAligned=*/false);
}

bool SealAndActivateAll() {
    return g_engine.SealAndActivateBatch();
}

bool InstallStandaloneDetour5(std::uintptr_t site,
                              void* detourFn,
                              void** origSlotToPublish,
                              const std::uint8_t expected5[5],
                              bool* outWasChained,
                              std::uintptr_t* outChainedTarget,
                              std::uintptr_t* outRelay,
                              char* outErrBuf,
                              std::size_t errBufCap) {
    mhw_hook::DetourInfo info{};
    const bool ok = g_engine.InstallStandalone5(
        site, detourFn, origSlotToPublish, expected5, &info);
    if (!ok) {
        if (outErrBuf && errBufCap > 0U) {
            std::snprintf(outErrBuf, errBufCap, "%s", info.error);
        }
        return false;
    }
    if (outWasChained)    *outWasChained    = info.wasChained;
    if (outChainedTarget) *outChainedTarget = info.chainedTarget;
    if (outRelay)         *outRelay         = info.relay;
    return true;
}

bool WasUnchainedOverwrite5(std::uintptr_t site,
                            std::uintptr_t ourRelay,
                            const std::uint8_t expected5[5]) noexcept {
    return mhw_hook::WasUnchainedOverwrite5(site, ourRelay, expected5);
}

void RemoveAllHooks() {
    g_engine.RemoveAll();
}

} // namespace hook
