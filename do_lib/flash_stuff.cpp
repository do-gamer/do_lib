#include "flash_stuff.h"
#include <subhook/subhook.h>
#include <cerrno>
#include <sys/mman.h>

#include "memory.h"
#include "utils.h"
#include "darkorbit.h"
#include "offsets.h"

typedef uintptr_t (*mouse_release_t)(uintptr_t, int, int, int);
mouse_release_t mouse_release_f = nullptr;

typedef uintptr_t (*mouse_press_t)(uintptr_t, int, int, int);
mouse_press_t mouse_press_f = nullptr;

typedef uintptr_t (*getproperty_t)(uintptr_t, avm::Multiname *, avm::VTable *);
getproperty_t getproperty_f = nullptr;

typedef void (*setproperty_t)(avm::Toplevel *, Atom, avm::Multiname *, Atom , avm::VTable *);
setproperty_t  setproperty_f = nullptr;

// Same function as getproperty_f, with its real signature (Toplevel::getproperty is a member)
typedef Atom (*toplevel_getproperty_t)(avm::Toplevel *, Atom, avm::Multiname *, avm::VTable *);
toplevel_getproperty_t toplevel_getproperty_f = nullptr;

typedef uintptr_t (*get_traits_binding_t)(avm::Traits *);
get_traits_binding_t get_traits_binding_f = nullptr;

typedef uintptr_t (*newarray_t)(avm::MethodEnv *, uint32_t, void *);
newarray_t newarray_f = nullptr;

typedef void (*verifyMethod_t)(avm::MethodInfo* m, avm::Toplevel *toplevel, avm::AbcEnv* abc_env);
verifyMethod_t verify_method = nullptr;

typedef avm::String *(*newstring_t)(avm::AvmCore *core, const char *, int32_t , int32_t , bool, bool);
newstring_t newstring_f = nullptr;

typedef avm::ScriptObject *(*finddef_t)(avm::MethodEnv *, avm::Multiname *);
finddef_t finddef_f = nullptr;

typedef avm::MethodSignature *(*get_method_signature_t)(avm::MethodInfo *mi);
get_method_signature_t get_method_signature_f = nullptr;

uintptr_t gcheap_instance_slot = 0;


subhook::Hook *free_chunk_hook = nullptr;
subhook::Hook *verify_jit_hook = nullptr;



// Call the original through subhook's trampoline when it could be built (hook stays
// installed, no code patching per call, safe if another thread enters meanwhile).
// Otherwise fall back to temporarily removing the hook.
void verify_jit(uintptr_t _this, avm::MethodInfo *method, uintptr_t ms, uintptr_t toplevel, avm::AbcEnv *abc_env, uintptr_t osr)
{
    if (auto *trampoline = reinterpret_cast<decltype(verify_jit) *>(verify_jit_hook->GetTrampoline()))
    {
        trampoline(_this, method, ms, toplevel, abc_env, osr);
    }
    else
    {
        subhook::ScopedHookRemove hk(verify_jit_hook);
        reinterpret_cast<decltype(verify_jit) *>(verify_jit_hook->GetSrc())(_this, method, ms, toplevel, abc_env, osr);
    }
    Darkorbit::get().notify_jit(method);
}

void free_chunk(uintptr_t _this, uintptr_t chunk)
{
    Darkorbit::get().notify_freechunk(chunk);

    if (auto *trampoline = reinterpret_cast<decltype(free_chunk) *>(free_chunk_hook->GetTrampoline()))
    {
        trampoline(_this, chunk);
    }
    else
    {
        subhook::ScopedHookRemove hk(free_chunk_hook);
        reinterpret_cast<decltype(free_chunk) *>(free_chunk_hook->GetSrc())(_this, chunk);
    }
}

uintptr_t get_input_param()
{
    static uintptr_t input_param = 0;
    if (!input_param)
    {
        uintptr_t input_thing_vtable = memory::get_pages("libpepflashplayer").at(0).start + offsets::input_thing_vt;
        uintptr_t input_thing = memory::query_memory(reinterpret_cast<uint8_t *>(&input_thing_vtable), sizeof(uintptr_t), 8);

        if (!input_thing)
        {
            utils::log("[!] Failed to find input param\n");
            return 0;
        }
        input_param = memory::read<uintptr_t>(input_thing + 0xa8, 0x3e8);
    }
    return input_param;
}

void flash_stuff::mouse_release(int x, int y, int button)
{
    uintptr_t param1 = get_input_param();
    if (param1)
    {
        mouse_release_f(param1, x, y, button);
    }
}

void flash_stuff::mouse_press(int x, int y, int button)
{
    uintptr_t param1 = get_input_param();
    if (param1)
    {
        mouse_press_f(param1, x, y, button);
    }
}

bool flash_stuff::hasproperty(avm::ScriptObject *obj, const std::string &prop_name)
{
    return obj->vtable->traits->parse_traits().has_trait(prop_name);
}

uintptr_t flash_stuff::getproperty(uintptr_t obj, avm::Multiname *mm, avm::VTable *vtable)
{
    return getproperty_f(obj, mm, vtable);
}

Atom flash_stuff::get_property(avm::ScriptObject *obj, avm::Multiname *mn)
{
    // atoms of objects carry kObjectType (1) in the low bits
    return toplevel_getproperty_f(obj->vtable->toplevel, reinterpret_cast<Atom>(obj) | 1, mn, obj->vtable);
}

void flash_stuff::setproperty(avm::ScriptObject *obj, avm::Multiname *mn, Atom value)
{
    return setproperty_f(obj->vtable->toplevel, reinterpret_cast<Atom>(obj), mn, value, obj->vtable);
}

void flash_stuff::set_property(avm::ScriptObject *obj, avm::Multiname *mn, Atom value)
{
    // atoms of objects carry kObjectType (1) in the low bits
    setproperty_f(obj->vtable->toplevel, reinterpret_cast<Atom>(obj) | 1, mn, value, obj->vtable);
}

uintptr_t flash_stuff::gettraitsbinding(avm::Traits *traits)
{
    return get_traits_binding_f(traits);
}

uintptr_t flash_stuff::newarray(avm::MethodEnv *env, uint32_t argc, void *argv)
{
    return newarray_f(env, argc, argv);
}

avm::String *flash_stuff::newstring(avm::AvmCore *core, const std::string &s)
{
    return newstring_f(core, s.data(), -1, 0, 0, 0);
}

avm::ScriptObject *flash_stuff::finddef(avm::MethodEnv *env, avm::Multiname *mn)
{
    return finddef_f(env, mn);
}

size_t flash_stuff::gc_heap_used_mb()
{
    if (!gcheap_instance_slot)
        return 0;
    auto *instance_ptr = *reinterpret_cast<uintptr_t **>(gcheap_instance_slot);
    uintptr_t heap = instance_ptr ? *instance_ptr : 0;
    return heap ? memory::read<size_t>(heap + offsets::gcheap_num_alloc) * 4096 / (1024 * 1024) : 0;
}

avm::MethodSignature *flash_stuff::get_method_signature(avm::MethodInfo *mi)
{
    return get_method_signature_f(mi);
}

// Flash uses DXT5 textures (ATF "compressedAlpha") only if the browser's GL has the extension
// GL_CHROMIUM_texture_compression_dxt5. Chromium renamed it to GL_ANGLE_texture_compression_dxt5,
// so flash takes its fallback, which reads the alpha from a second texture unit that nobody
// sets: the alpha of a DXT5 texture is then whatever another object left there (glows as
// rectangles, stray bars, e.g. the boxes' effects). Make flash look for the new name; it
// reads the string when it creates a GL context, long after it was loaded.
static void fix_dxt5_extension_name(uintptr_t base)
{
    static const char old_name[] = "GL_CHROMIUM_texture_compression_dxt5";
    static const char new_name[] = "GL_ANGLE_texture_compression_dxt5";
    static_assert(sizeof(new_name) <= sizeof(old_name), "the new name must fit in place");

    auto *name = reinterpret_cast<char *>(base + offsets::dxt5_extension_name);
    if (memcmp(name, old_name, sizeof(old_name)) != 0)
    {
        utils::log("[!] DXT5 extension name not found, textures with alpha may be drawn wrong\n");
        return;
    }

    const uintptr_t page_size = sysconf(_SC_PAGESIZE);
    const uintptr_t start = reinterpret_cast<uintptr_t>(name) & ~(page_size - 1);
    const size_t size = reinterpret_cast<uintptr_t>(name) + sizeof(new_name) - start;

    if (mprotect(reinterpret_cast<void *>(start), size, PROT_READ | PROT_WRITE) != 0)
    {
        utils::log("[!] Failed to fix the DXT5 extension name: {}\n", strerror(errno));
        return;
    }
    memcpy(name, new_name, sizeof(new_name));
    mprotect(reinterpret_cast<void *>(start), size, PROT_READ | PROT_EXEC); // as it was mapped
}

// all hooks installed in this process
static bool g_installed = false;

bool flash_stuff::installed()
{
    return g_installed;
}

bool flash_stuff::install()
{
    // dlopen may be called several times for the same library; hooking twice would make
    // the trampoline jump into our own hook forever
    if (g_installed)
        return true;

    uintptr_t base = 0;
    try
    {
        base = memory::get_pages("libpepflashplayer").at(0).start;
    }
    catch (...)
    {
        utils::log("[!] Failed to find flash lib\n");
        return false;
    }

    fix_dxt5_extension_name(base);

    // function pointers first: the hooks can trigger Darkorbit::install(), which uses them
    getproperty_f           = reinterpret_cast<getproperty_t>(base + offsets::getproperty);
    toplevel_getproperty_f  = reinterpret_cast<toplevel_getproperty_t>(base + offsets::getproperty);
    setproperty_f           = reinterpret_cast<setproperty_t>(base + offsets::setproperty);
    get_traits_binding_f    = reinterpret_cast<get_traits_binding_t>(base + offsets::get_traits_binding);
    newarray_f              = reinterpret_cast<newarray_t>(base + offsets::newarray);
    newstring_f             = reinterpret_cast<newstring_t>(base + offsets::newstring);
    finddef_f               = reinterpret_cast<finddef_t>(base + offsets::finddef);
    mouse_release_f         = reinterpret_cast<mouse_release_t>(base + offsets::mouse_release);
    mouse_press_f           = reinterpret_cast<mouse_press_t>(base + offsets::mouse_press);
    get_method_signature_f  = reinterpret_cast<get_method_signature_t>(base + offsets::get_method_sig);
    gcheap_instance_slot    = base + offsets::gcheap_instance_got;

    // free_chunk first: verify_jit may lead to install() and hooks that rely on it
    free_chunk_hook = new subhook::Hook(
                reinterpret_cast<void *>(base + offsets::free_chunk),
                reinterpret_cast<void *>(free_chunk),
                subhook::HookFlags::HookFlag64BitOffset);

    if (!free_chunk_hook->Install())
    {
        utils::log("[!] Failed to install free_chunk hook\n");
        return false;
    }

    verify_jit_hook = new subhook::Hook(
                reinterpret_cast<void *>(base + offsets::verifyjit),
                reinterpret_cast<void *>(verify_jit),
                subhook::HookFlags::HookFlag64BitOffset);

    if (!verify_jit_hook->Install())
    {
        utils::log("[!] Failed to install verify_jit hook\n");
        free_chunk_hook->Remove(); // all or nothing
        return false;
    }

    g_installed = true;
    utils::log("[+] Flash hooks installed (trampolines: {}, {})\n",
               verify_jit_hook->GetTrampoline() != nullptr, free_chunk_hook->GetTrampoline() != nullptr);
    return true;
}

void flash_stuff::uninstall()
{
    if (verify_jit_hook && verify_jit_hook->IsInstalled())
    {
        verify_jit_hook->Remove();
    }

    if (free_chunk_hook && free_chunk_hook->IsInstalled())
    {
        free_chunk_hook->Remove();
    }
}
