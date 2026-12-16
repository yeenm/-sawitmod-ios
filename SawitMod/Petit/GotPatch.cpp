// ============================================================================
//  GotPatch.cpp — iOS 版 GOT 槽替换（Mach-O，改数据指针，不动代码段）
// ----------------------------------------------------------------------------
//  安卓版解析 ELF 动态段（R_AARCH64_JUMP_SLOT / GLOB_DAT）；iOS 镜像没有 ELF，
//  对应的物是 Mach-O 的 __got / __la_symbol_ptr（非授权指针槽）。这里：
//    * 用 dyld 枚举已加载镜像（"UnityFramework" / "main" 主程序）
//    * 扫描 __got / __la_symbol_ptr 段，按「槽里当前值 == 目标函数地址」匹配
//      （dyld 已完成 bind，chained fixups 也已经在运行时解析成真实指针）
//    * 跳过 __auth_got / __auth_ptr（arm64e 认证指针，写入会破坏 PAC）
//    * 用 vm_protect/mprotect 临时加写权限，写完恢复原保护
//  仍然不改任何 .text 代码段，绕开代码完整性校验（与安卓版同一思路）。
// ============================================================================
#include "GotPatch.h"

#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/vm_map.h>
#include <sys/mman.h>
#include <unistd.h>
#include <dlfcn.h>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <string>

namespace gp {
namespace {

struct ImageInfo {
    const struct mach_header_64 *hdr = nullptr;
    intptr_t slide = 0;
    const char *path = nullptr;
};

const char *base_name(const char *path) {
    if (!path) return "";
    const char *b = strrchr(path, '/');
    return b ? b + 1 : path;
}

bool find_image(const char *image, ImageInfo &out) {
    const uint32_t count = _dyld_image_count();
    const bool wantMain = (!image || !image[0] || strcmp(image, "main") == 0);
    if (wantMain) {
        const struct mach_header_64 *h =
                (const struct mach_header_64 *) _dyld_get_image_header(0);
        if (!h || h->magic != MH_MAGIC_64) return false;
        out.hdr = h;
        out.slide = _dyld_get_image_vmaddr_slide(0);
        out.path = _dyld_get_image_name(0);
        return true;
    }
    for (uint32_t i = 0; i < count; i++) {
        const char *name = _dyld_get_image_name(i);
        if (!name) continue;
        if (strcmp(base_name(name), image) != 0) continue;
        const struct mach_header_64 *h =
                (const struct mach_header_64 *) _dyld_get_image_header(i);
        if (!h || h->magic != MH_MAGIC_64) continue;
        out.hdr = h;
        out.slide = _dyld_get_image_vmaddr_slide(i);
        out.path = name;
        return true;
    }
    return false;
}

void *resolve_symbol(const char *symbol) {
    if (!symbol) return nullptr;
    void *p = dlsym(RTLD_DEFAULT, symbol);
    if (!p) {
        void *h = dlopen("/usr/lib/libSystem.B.dylib", RTLD_LAZY);
        if (h) p = dlsym(h, symbol);
    }
    return p;
}

bool section_is_got(const section_64 *sect) {
    if (!sect) return false;
    if (strncmp(sect->sectname, "__auth_got", 16) == 0 ||
        strncmp(sect->sectname, "__auth_ptr", 16) == 0) {
        return false;   // arm64e 认证指针，写入普通地址会触发 PAC 失败
    }
    const uint32_t type = sect->flags & SECTION_TYPE;
    if (type == S_NON_LAZY_SYMBOL_POINTERS || type == S_LAZY_SYMBOL_POINTERS) return true;
    if (strncmp(sect->sectname, "__got", 16) == 0) return true;
    if (strncmp(sect->sectname, "__la_symbol_ptr", 16) == 0) return true;
    if (strncmp(sect->sectname, "__nl_symbol_ptr", 16) == 0) return true;
    return false;
}

uintptr_t strip_pointer(void *raw) {
    // arm64e 指针高位带 PAC 签名位；普通 arm64 的地址同样在这个掩码范围内。
    return ((uintptr_t) raw) & (uintptr_t) 0x0000FFFFFFFFFFFFULL;
}

bool make_writable(void *addr, size_t len, vm_prot_t *oldProt) {
    vm_address_t page = (vm_address_t) addr & ~(vm_address_t) (getpagesize() - 1);
    vm_size_t span = (vm_size_t) ((uintptr_t) addr + len - (uintptr_t) page);
    *oldProt = VM_PROT_READ;
    vm_address_t regionAddr = page;
    vm_size_t regionSize = 0;
    vm_region_basic_info_data_64_t info{};
    mach_msg_type_number_t infoCount = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t objectName = MACH_PORT_NULL;
    if (vm_region_64(mach_task_self(), &regionAddr, &regionSize, VM_REGION_BASIC_INFO_64,
                     (vm_region_info_t) &info, &infoCount, &objectName) == KERN_SUCCESS) {
        *oldProt = (vm_prot_t) info.protection;
        if (objectName != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), objectName);
    }
    if (vm_protect(mach_task_self(), page, span, false,
                   VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
        if (mprotect((void *) page, span, PROT_READ | PROT_WRITE) != 0) return false;
    }
    return true;
}

void restore_protection(void *addr, size_t len, vm_prot_t oldProt) {
    vm_address_t page = (vm_address_t) addr & ~(vm_address_t) (getpagesize() - 1);
    vm_size_t span = (vm_size_t) ((uintptr_t) addr + len - (uintptr_t) page);
    if (vm_protect(mach_task_self(), page, span, false, oldProt) != KERN_SUCCESS) {
        vm_protect(mach_task_self(), page, span, false, VM_PROT_READ);
    }
}

void *patch_image(const ImageInfo &img, void *target, void *replacement) {
    const struct mach_header_64 *hdr = img.hdr;
    if (!hdr || !target) return nullptr;
    const uint8_t *cur = (const uint8_t *) (hdr + 1);
    for (uint32_t i = 0; i < hdr->ncmds; i++) {
        const struct load_command *cmd = (const struct load_command *) cur;
        if (!cmd || cmd->cmdsize < sizeof(struct load_command)) break;
        if (cmd->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *seg = (const struct segment_command_64 *) cmd;
            if ((seg->initprot & VM_PROT_EXECUTE) != 0) {
                cur += cmd->cmdsize;
                continue;
            }
            const struct section_64 *sects =
                    (const struct section_64 *) ((const uint8_t *) seg + sizeof(*seg));
            for (uint32_t s = 0; s < seg->nsects; s++) {
                const struct section_64 *sect = &sects[s];
                if (!section_is_got(sect)) continue;
                if (sect->size < sizeof(void *)) continue;
                void **slots = (void **) (uintptr_t) (sect->addr + img.slide);
                const size_t n = (size_t) (sect->size / sizeof(void *));
                for (size_t k = 0; k < n; k++) {
                    void *rawNow = slots[k];
                    if (!rawNow) continue;
                    if (strip_pointer(rawNow) != strip_pointer(target)) continue;
                    vm_prot_t oldProt = VM_PROT_READ;
                    if (!make_writable(&slots[k], sizeof(void *), &oldProt)) continue;
                    // 非认证 GOT 槽（__got/__la_symbol_ptr）由普通 blr 调用，
                    // arm64e 上写入前剥掉函数指针高位的 PAC 签名位。
                    slots[k] = (void *) strip_pointer(replacement);
                    restore_protection(&slots[k], sizeof(void *), oldProt);
                    return rawNow;
                }
            }
        }
        cur += cmd->cmdsize;
    }
    return nullptr;
}

} // namespace

bool Loaded(const char *image) {
    ImageInfo img;
    return find_image(image, img);
}

void *Replace(const char *image, const char *symbol, void *replacement) {
    ImageInfo img;
    if (!find_image(image, img)) return nullptr;
    void *target = resolve_symbol(symbol);
    if (!target) return nullptr;
    return patch_image(img, target, replacement);
}

} // namespace gp
