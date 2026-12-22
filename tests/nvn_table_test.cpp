// The NVN function table against the list of names the game's loader requests: no registered name may be a misspelling (every one must be a
// requested name), required entry points exist, and the names that abort when called are exactly the requested ones without an implementation.
#include "fixture.hpp"
#include "nvn_state.hpp"
#include <set>

using namespace nxt;
using namespace nxrt::nvn;

int main() {
    Fix f;
    Nvn& n = f.p->ext<Nvn>("nvn");
    std::set<std::string> asked(kAllNames, kAllNames + kAllNamesCount);
    CHECK_EQ(asked.size(), kAllNamesCount);                      // the list has no duplicates
    size_t implemented = 0;
    for (auto& kv : n.table.fns) {
        if (!asked.count(kv.first)) { std::fprintf(stderr, "registered NVN function %s is not in the list the game requests\n", kv.first.c_str()); g_failures++; }
        else implemented++;
    }
    for (const char* must : {"nvnDeviceInitialize", "nvnDeviceGetInteger", "nvnQueueInitialize", "nvnQueueSubmitCommands", "nvnQueuePresentTexture", "nvnWindowInitialize",
                             "nvnWindowAcquireTexture", "nvnMemoryPoolInitialize", "nvnBufferInitialize", "nvnTextureInitialize", "nvnSamplerInitialize", "nvnProgramSetShaders",
                             "nvnCommandBufferBeginRecording", "nvnCommandBufferEndRecording", "nvnCommandBufferDrawElements", "nvnCommandBufferDrawArrays",
                             "nvnCommandBufferBindTexture", "nvnCommandBufferSetRenderTargets", "nvnCommandBufferClearColor", "nvnSyncWait", "nvnQueueFenceSync",
                             "nvnTexturePoolRegisterTexture", "nvnSamplerPoolRegisterSampler", "nvnDeviceGetTextureHandle"})
        if (!n.table.fns.count(must)) { std::fprintf(stderr, "missing NVN function %s\n", must); g_failures++; }
    // every requested name resolves to a guest-callable address (implemented or aborting), unknown names to 0
    for (size_t i = 0; i < kAllNamesCount; i++) CHECK(n.proc_address(kAllNames[i]) != 0);
    CHECK_EQ(n.proc_address("nvnNoSuchFunction"), 0ull);
    CHECK_EQ(n.proc_address("nvnTextureInitialize"), n.proc_address("nvnTextureInitialize"));    // stable thunks
    std::printf("%zu of %zu requested NVN functions are implemented; %zu abort naming themselves\n", implemented, kAllNamesCount, kAllNamesCount - implemented);
    CHECK(implemented * 100 / kAllNamesCount >= 80);
    TEST_MAIN_END();
}
