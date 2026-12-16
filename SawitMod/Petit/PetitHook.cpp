// ============================================================================
//  PetitHook.cpp — inline hook 统一入口实现
// ============================================================================
#include "PetitHook.h"

#include "Includes/Dobby/dobby.h"

#include <sys/mman.h>
#include <atomic>
#include <cstdlib>
#include <cstring>

namespace petithook {

bool Available() {
    static std::atomic<int> cached{-1};
    int v = cached.load();
    if (v >= 0) return v == 1;

    const char *env = getenv("PETIT_ALLOW_HOOK");
    if (env && env[0]) {
        v = (strcmp(env, "0") == 0) ? 0 : 1;
        cached.store(v);
        return v == 1;
    }

    // 侧载 iOS 没有 JIT：mmap(PROT_EXEC) 会直接失败；越狱/TrollStore 才会成功。
    void *p = mmap(nullptr, 16 * 1024, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p != MAP_FAILED) {
        munmap(p, 16 * 1024);
        v = 1;
    } else {
        v = 0;
    }
    cached.store(v);
    return v == 1;
}

int Hook(void *address, void *replace_func, void **origin_func) {
    if (origin_func) *origin_func = nullptr;
    if (!address || !replace_func) return RS_FAILED;
    if (!Available()) return RS_FAILED;
    return DobbyHook(address, replace_func, origin_func);
}

} // namespace petithook
