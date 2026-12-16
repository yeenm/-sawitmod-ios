// ============================================================================
//  Il2cppMini.cpp — 极简 il2cpp 桥实现
//
//  结构体布局取自 Unity IL2CPP 2019+（与 PC 端 dump 出来的 Il2Cpp.h 同款），
//  只用到 Il2CppClass 的前缀字段、MethodInfo 的 methodPointer/name、
//  FieldInfo 的 offset/parent —— 这些字段在 2018~2022 各版本里位置稳定。
// ============================================================================
#include "Il2cppMini.h"
#include "PetitCommon.h"

#include <dlfcn.h>
#include <unistd.h>
#include <mach-o/dyld.h>
#include <cstring>
#include <ctime>
#include <mutex>
#include <vector>

#define LOGI(...) petit::Log("[PetitIl2Cpp] " __VA_ARGS__)

namespace il2 {
namespace {

// ---------------- IL2CPP 结构体（前缀） ----------------
struct Il2CppType {
    void *data;
    unsigned int bits;
};

struct Il2CppClass;

struct Il2CppObject {
    Il2CppClass *klass;
    void *monitor;
};

struct Il2CppClass_1 {
    void *image;
    void *gc_desc;
    const char *name;
    const char *namespaze;
    Il2CppType *byval_arg;
    Il2CppType *this_arg;
    Il2CppClass *element_class;
    Il2CppClass *castClass;
    Il2CppClass *declaringType;
    Il2CppClass *parent;
    void *generic_class;
    void *typeDefinition;
    void *interopData;
    void *fields;
    void *events;
    void *properties;
    void *methods;
};

struct Il2CppClass {
    Il2CppClass_1 _1;
    void *static_fields;
};

struct MethodInfo {
    void *methodPointer;
    void *invoker_method;
    const char *name;
    Il2CppClass *declaring_type;
    const Il2CppType *return_type;
    const void *parameters;
};

struct FieldInfo {
    const char *name;
    const Il2CppType *type;
    Il2CppClass *parent;
    int32_t offset;
    uint32_t token;
};

struct Il2CppString {
    Il2CppClass *klass;
    void *monitor;
    int32_t length;
    uint16_t start_char;
};

// ---------------- 函数指针 ----------------
struct Api {
    bool ok = false;
    bool tried = false;

    void *(*domain_get)() = nullptr;
    void **(*domain_get_assemblies)(const void *, size_t *) = nullptr;
    const void *(*assembly_get_image)(const void *) = nullptr;
    const char *(*image_get_name)(void *) = nullptr;
    void *(*class_from_name)(const void *, const char *, const char *) = nullptr;
    void *(*class_get_method_from_name)(void *, const char *, int) = nullptr;
    void *(*class_get_field_from_name)(void *, const char *) = nullptr;
    int32_t(*field_get_offset)(void *) = nullptr;
    void (*field_static_get_value)(void *, void *) = nullptr;
    void (*field_static_set_value)(void *, void *) = nullptr;
    void *(*runtime_invoke)(const void *, void *, void **, void **) = nullptr;
    void *(*thread_attach)(void *) = nullptr;
    void (*thread_detach)(void *) = nullptr;
    void *(*string_new)(const char *) = nullptr;
    uint16_t *(*string_chars)(void *) = nullptr;
    void *(*object_new)(void *) = nullptr;
    void *(*gchandle_new)(void *, bool) = nullptr;
};

Api g_api;
std::mutex g_mtx;
std::string g_err;

void set_err(const char *s) {
    g_err = s ? s : "";
}

// iOS 没有 libil2cpp.so：Unity 把 il2cpp_* 导出放进主程序或 UnityFramework。
// 它们可能以 RTLD_LOCAL 载入，所以先试主程序句柄，再逐个镜像 dlopen(RTLD_NOLOAD)。
void *open_il2cpp() {
    for (int attempt = 0; attempt < 2; attempt++) {
        void *mainH = dlopen(nullptr, RTLD_LAZY);
        if (mainH && dlsym(mainH, "il2cpp_domain_get")) return mainH;
        const uint32_t count = _dyld_image_count();
        for (uint32_t i = 0; i < count; i++) {
            const char *name = _dyld_get_image_name(i);
            if (!name || !name[0]) continue;
            void *h = dlopen(name, RTLD_LAZY | RTLD_NOLOAD);
            if (!h) continue;
            if (dlsym(h, "il2cpp_domain_get")) return h;
            dlclose(h);
        }
        if (attempt == 0) usleep(500 * 1000);
    }
    return nullptr;
}

#define RESOLVE(field, symbol)                                                        \
    do {                                                                              \
        g_api.field = (decltype(g_api.field)) dlsym(h, symbol);                        \
        if (!g_api.field) {                                                           \
            LOGI("缺少导出 %s", symbol);                                              \
            --missing;                                                                \
        }                                                                             \
    } while (0)

bool do_init() {
    void *h = open_il2cpp();
    if (!h) {
        set_err("il2cpp_* 导出尚未可用（不是 IL2CPP 包，或注入时机过早）");
        return false;
    }
    int missing = 0;
    RESOLVE(domain_get, "il2cpp_domain_get");
    RESOLVE(domain_get_assemblies, "il2cpp_domain_get_assemblies");
    RESOLVE(assembly_get_image, "il2cpp_assembly_get_image");
    RESOLVE(image_get_name, "il2cpp_image_get_name");
    RESOLVE(class_from_name, "il2cpp_class_from_name");
    RESOLVE(class_get_method_from_name, "il2cpp_class_get_method_from_name");
    RESOLVE(class_get_field_from_name, "il2cpp_class_get_field_from_name");
    RESOLVE(field_get_offset, "il2cpp_field_get_offset");
    RESOLVE(field_static_get_value, "il2cpp_field_static_get_value");
    RESOLVE(field_static_set_value, "il2cpp_field_static_set_value");
    RESOLVE(runtime_invoke, "il2cpp_runtime_invoke");
    RESOLVE(thread_attach, "il2cpp_thread_attach");
    RESOLVE(thread_detach, "il2cpp_thread_detach");
    RESOLVE(string_new, "il2cpp_string_new");
    RESOLVE(string_chars, "il2cpp_string_chars");
    RESOLVE(object_new, "il2cpp_object_new");
    // gchandle 可选
    g_api.gchandle_new = (decltype(g_api.gchandle_new)) dlsym(h, "il2cpp_gchandle_new");
#undef RESOLVE

    if (missing < 0) {
        char b[96];
        snprintf(b, sizeof(b), "缺少 %d 个 il2cpp 导出", -missing);
        set_err(b);
        return false;
    }
    g_api.ok = true;
    set_err("");
    LOGI("il2cpp 桥就绪（assemblies 会在下面探测）");
    return true;
}

Api &api() {
    std::lock_guard<std::mutex> lk(g_mtx);
    // 首次调用常常发生在游戏还没把 libil2cpp.so 起来的时候，
    // 所以失败后允许重试（3 秒一次），否则后面永远拿不到 il2cpp。
    if (!g_api.ok) {
        static long long lastTryMs = 0;
        struct timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        const long long now = (long long) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        if (lastTryMs == 0 || now - lastTryMs >= 3000) {
            lastTryMs = now;
            g_api.tried = true;
            do_init();
        }
    }
    return g_api;
}

std::vector<void *> assemblies(size_t *count) {
    std::vector<void *> out;
    Api &a = api();
    if (!a.ok) {
        if (count) *count = 0;
        return out;
    }
    void *dom = a.domain_get ? a.domain_get() : nullptr;
    if (!dom) {
        if (count) *count = 0;
        return out;
    }
    size_t n = 0;
    void **arr = a.domain_get_assemblies(dom, &n);
    if (arr) {
        out.reserve(n);
        for (size_t i = 0; i < n; i++) out.push_back(arr[i]);
    }
    if (count) *count = out.size();
    return out;
}

} // namespace

bool Init() {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (g_api.ok) return true;
    g_api.tried = true;
    return do_init();
}

bool Ready() {
    std::lock_guard<std::mutex> lk(g_mtx);
    return g_api.ok;
}

void Attach() {
    Api &a = api();
    if (!a.ok || !a.thread_attach || !a.domain_get) return;
    void *dom = a.domain_get();
    if (dom) a.thread_attach(dom);
}

void Detach() {
    Api &a = api();
    if (!a.ok || !a.thread_detach) return;
    a.thread_detach(nullptr);
}

int AssemblyCount() {
    size_t n = 0;
    assemblies(&n);
    return (int) n;
}

void *Image(const char *imageName) {
    if (!imageName) return nullptr;
    Api &a = api();
    if (!a.ok) return nullptr;
    size_t n = 0;
    std::vector<void *> as = assemblies(&n);
    for (size_t i = 0; i < n; i++) {
        const void *img = a.assembly_get_image(as[i]);
        if (!img) continue;
        const char *name = a.image_get_name((void *) img);
        if (name && strcmp(name, imageName) == 0) return (void *) img;
    }
    return nullptr;
}

void *ClassInImage(const char *imageName, const char *ns, const char *name) {
    Api &a = api();
    if (!a.ok) return nullptr;
    void *img = Image(imageName);
    if (!img) return nullptr;
    return a.class_from_name(img, ns ? ns : "", name);
}

void *ClassAnywhere(const char *ns, const char *name) {
    Api &a = api();
    if (!a.ok || !name) return nullptr;
    size_t n = 0;
    std::vector<void *> as = assemblies(&n);
    for (size_t i = 0; i < n; i++) {
        const void *img = a.assembly_get_image(as[i]);
        if (!img) continue;
        void *k = a.class_from_name(img, ns ? ns : "", name);
        if (k) return k;
    }
    return nullptr;
}

void *ClassBySimpleName(const char *name, std::string *outNs, std::string *outImage) {
    Api &a = api();
    if (!a.ok || !name) return nullptr;
    size_t n = 0;
    std::vector<void *> as = assemblies(&n);

    // 常见命名空间优先（命中率高，避免遍历几千个类）
    static const char *kNs[] = {"XLua", "XLua.LuaDLL", "", "System", "UnityEngine", nullptr};
    for (int k = 0; kNs[k]; k++) {
        for (size_t i = 0; i < n; i++) {
            const void *img = a.assembly_get_image(as[i]);
            if (!img) continue;
            void *klass = a.class_from_name(img, kNs[k], name);
            if (klass) {
                if (outNs) *outNs = kNs[k];
                if (outImage) {
                    const char *in = a.image_get_name((void *) img);
                    *outImage = in ? in : "";
                }
                return klass;
            }
        }
    }
    return nullptr;
}

void *Method(void *klass, const char *name, int argc) {
    Api &a = api();
    if (!a.ok || !klass || !name) return nullptr;
    return a.class_get_method_from_name(klass, name, argc);
}

void *MethodPtr(void *methodInfo) {
    if (!methodInfo) return nullptr;
    return ((MethodInfo *) methodInfo)->methodPointer;
}

const char *MethodName(void *methodInfo) {
    if (!methodInfo) return "";
    const char *n = ((MethodInfo *) methodInfo)->name;
    return n ? n : "";
}

std::string ClassName(void *klass) {
    if (!klass) return "";
    auto *c = (Il2CppClass *) klass;
    const char *ns = c->_1.namespaze;
    const char *n = c->_1.name;
    std::string s;
    if (ns && ns[0]) {
        s += ns;
        s += ".";
    }
    s += n ? n : "?";
    return s;
}

void *Field(void *klass, const char *name) {
    Api &a = api();
    if (!a.ok || !klass || !name) return nullptr;
    return a.class_get_field_from_name(klass, name);
}

int FieldOffset(void *field) {
    Api &a = api();
    if (!a.ok || !field) return -1;
    return (int) a.field_get_offset(field);
}

void *StaticFieldAddr(void *klass, const char *fieldName) {
    Api &a = api();
    if (!a.ok || !klass || !fieldName) return nullptr;
    void *f = a.class_get_field_from_name(klass, fieldName);
    if (!f) return nullptr;
    auto *klassC = (Il2CppClass *) klass;
    if (!klassC->static_fields) return nullptr;
    int32_t off = (int32_t) a.field_get_offset(f);
    return (char *) klassC->static_fields + off;
}

void *RuntimeInvoke(void *methodInfo, void *obj, void **params, void **exc) {
    Api &a = api();
    if (!a.ok || !methodInfo) return nullptr;
    void *exception = nullptr;
    void *ret = a.runtime_invoke((const void *) methodInfo, obj, params, &exception);
    if (exc) *exc = exception;
    return ret;
}

void *NewString(const char *utf8) {
    Api &a = api();
    if (!a.ok || !a.string_new || !utf8) return nullptr;
    return a.string_new(utf8);
}

std::string StringOf(void *il2cppString) {
    if (!il2cppString) return "";
    auto *s = (Il2CppString *) il2cppString;
    const int32_t len = s->length;
    if (len <= 0) return "";
    // UTF-16 -> UTF-8
    std::string out;
    out.reserve((size_t) len * 3);
    const uint16_t *p = &s->start_char;
    for (int32_t i = 0; i < len; i++) {
        uint32_t c = p[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < len) {
            uint32_t lo = p[i + 1];
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                i++;
            }
        }
        if (c < 0x80) {
            out += (char) c;
        } else if (c < 0x800) {
            out += (char) (0xC0 | (c >> 6));
            out += (char) (0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            out += (char) (0xE0 | (c >> 12));
            out += (char) (0x80 | ((c >> 6) & 0x3F));
            out += (char) (0x80 | (c & 0x3F));
        } else {
            out += (char) (0xF0 | (c >> 18));
            out += (char) (0x80 | ((c >> 12) & 0x3F));
            out += (char) (0x80 | ((c >> 6) & 0x3F));
            out += (char) (0x80 | (c & 0x3F));
        }
    }
    return out;
}

void *NewObject(void *klass) {
    Api &a = api();
    if (!a.ok || !a.object_new || !klass) return nullptr;
    return a.object_new(klass);
}

uintptr_t ReadPtrField(void *obj, void *klass, const char *fieldName) {
    if (!obj || !klass || !fieldName) return 0;
    int off = FieldOffset(Field(klass, fieldName));
    if (off < 0) return 0;
    return *(uintptr_t *) ((char *) obj + off);
}

int64_t ReadIntField(void *obj, void *klass, const char *fieldName) {
    if (!obj || !klass || !fieldName) return 0;
    int off = FieldOffset(Field(klass, fieldName));
    if (off < 0) return 0;
    return *(int32_t *) ((char *) obj + off);
}

const char *LastError() { return g_err.c_str(); }

} // namespace il2
