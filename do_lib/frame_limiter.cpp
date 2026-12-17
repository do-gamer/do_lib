#include "frame_limiter.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "darkorbit.h"
#include "utils.h"

// The game sets its own rate at times: put the limit back this often
static constexpr uint64_t CHECK_INTERVAL_MS = 1000;
// Flex sets 1000 while it builds a window, and then puts back the rate it read before
static constexpr double MAX_GAME_RATE = 240;
// The game's own check takes fewer than 10 FPS for a slow computer: skipped below this limit
static constexpr uint32_t FPS_CHECK_MIN = 15;
// The bot's calls run this often between the frames
static constexpr double PUMP_INTERVAL_MS = 20;

// Flash may keep a rate with less precision than a double
static bool same_rate(double a, double b)
{
    return std::fabs(a - b) < 0.01;
}

static avm::ScriptObject *atom_object(Atom a)
{
    return (a & 7) == 1 ? reinterpret_cast<avm::ScriptObject *>(a & ~Atom(7)) : nullptr;
}

void FrameLimiter::reset(avm::ScriptObject *app)
{
    m_app = app;
    m_stage_mn = m_rate_mn = nullptr;
    m_failed = false;
    m_limit = 0;
    m_set_rate = 0;
    m_game_rate = 60;
    m_checked_ms = 0;
    m_timer = nullptr;
    m_pump_hooked = false;
    m_pump_failed = false;
    m_check_skipped = false;
}

bool FrameLimiter::fail(const char *why)
{
    if (!m_failed)
        utils::log("[fps] can't limit the frame rate: {}\n", why);
    m_failed = true;
    m_limit = 0;
    return false;
}

// Flash's own names, the same in every client
bool FrameLimiter::resolve()
{
    if (m_rate_mn)
        return true;
    m_stage_mn = m_game.m_const_pool->find_public("", "stage");
    m_rate_mn = m_game.m_const_pool->find_public("", "frameRate");
    return (m_stage_mn && m_rate_mn) || fail("public 'stage' or 'frameRate' not found");
}

bool FrameLimiter::read_rate(double *rate)
{
    avm::ScriptObject *stage = atom_object(flash_stuff::get_property(m_app, m_stage_mn));
    if (!stage)
        return false;   // not on the stage (yet)
    if (!avm::number_of(flash_stuff::get_property(stage, m_rate_mn), rate) || !(*rate > 0))
        return fail("stage.frameRate has no value");
    return true;
}

void FrameLimiter::update(uint32_t limit)
{
    const uint64_t now = flash_ipc::now_ms();
    if (m_failed || !m_app || (!limit && !m_set_rate))
        return;   // nothing to do, also when there never was a limit
    if (limit == m_limit && now - m_checked_ms < CHECK_INTERVAL_MS)
        return;
    m_checked_ms = now;

    double rate = 0;
    if (!resolve() || !read_rate(&rate) || !m_game.m_installed)
        return;
    if (rate > MAX_GAME_RATE)
        return;   // for a moment only, see above: look again later

    // A rate that isn't ours was set by the game. Ours can come back after the limit is off: Flex
    // read it before building a window.
    const bool ours = m_set_rate && same_rate(rate, m_set_rate);
    if (!ours)
        m_game_rate = rate;
    const double want = limit || ours ? std::floor(limit ? std::min<double>(limit, m_game_rate) : m_game_rate) : rate;

    if (!same_rate(want, rate))
    {
        avm::ScriptObject *stage = atom_object(flash_stuff::get_property(m_app, m_stage_mn));
        if (!stage)
            return;
        flash_stuff::set_property(stage, m_rate_mn, (static_cast<Atom>(want) << 3) | 6);
        if (!m_game.m_installed || !read_rate(&rate))
            return;
        if (!same_rate(rate, want))
        {
            fail("stage.frameRate doesn't change");
            return;
        }
    }

    const bool changed = limit != m_limit;
    m_limit = limit;
    if (limit)
        m_set_rate = want;
    if (changed && limit)
        utils::log("[fps] limited to {} FPS\n", static_cast<int>(want));
    else if (changed)
        utils::log("[fps] no limit, {} FPS\n", static_cast<int>(want));

    if (limit && limit < FPS_CHECK_MIN)
        skip_fps_check();
    if (!m_game.m_installed)
        return;
    if (limit && 1000 / want > PUMP_INTERVAL_MS)
        start_pump();
    else
        stop_pump();
}

// new flash.utils.Timer(PUMP_INTERVAL_MS), its ticks run the bot's calls (Darkorbit::on_pump)
void FrameLimiter::start_pump()
{
    if (m_timer || m_pump_failed)
        return;
    const auto failed = [this](const char *why)
    {
        utils::log("[fps] the bot's calls wait for the next frame: {}\n", why);
        m_pump_failed = true;
    };

    avm::Multiname *mn = m_game.m_const_pool->find_public("flash.utils", "Timer");
    avm::ScriptObject *script = mn ? flash_stuff::finddef(m_game.m_main->vtable->einit, mn) : nullptr;
    auto *cls = script ? static_cast<avm::ClassClosure *>(atom_object(flash_stuff::get_property(script, mn))) : nullptr;
    avm::VTable *vtable = cls ? cls->vtable->ivtable : nullptr;
    if (!vtable)
        return failed("flash.utils.Timer not found");

    const uint32_t tick = vtable->method_index("tick"), start = vtable->method_index("start");
    if (!tick || !start || !vtable->method_index("stop"))
        return failed("methods of flash.utils.Timer not found");

    if (!m_pump_hooked)
    {
        avm::MethodEnv *env = vtable->methods[tick];
        // hooks are found by method id, and Flash's own code has ids of its own: never take over another hook
        auto it = m_game.m_hooks.find(env->method_info->id);
        if (it != m_game.m_hooks.end() && !it->second.removed)
            return failed("method id already hooked");
        m_game.hook_flash_function(env, [this](avm::MethodEnv *, uint32_t, uintptr_t *argv)
        {
            if (m_timer && avm::remove_kind(argv[0]) == reinterpret_cast<uintptr_t>(m_timer))
                m_game.on_pump();
        });
        m_pump_hooked = true;
    }

    Atom delay;
    const double ms = PUMP_INTERVAL_MS;
    std::memcpy(&delay, &ms, sizeof(delay));   // a Number parameter is passed as it is
    avm::ScriptObject *timer = cls->construct(delay);
    if (!timer || !m_game.m_installed)
        return;
    timer->call(start);
    if (m_game.m_installed)
        m_timer = timer;
}

void FrameLimiter::stop_pump()
{
    avm::ScriptObject *timer = m_timer;
    m_timer = nullptr;
    if (timer)
        timer->call(timer->vtable->method_index("stop"));
}

// Profiler.updateTimer(): skipped while the limit is that low, so those frames don't count later either
void FrameLimiter::skip_fps_check()
{
    if (m_check_skipped)
        return;
    m_check_skipped = true;
    const char *why = nullptr;
    LeakCleaner &game = m_game.m_cleaner;
    avm::VTable *profiler = game.instance_vtable("Profiler", &why);
    avm::MethodEnv *env = profiler ? game.hookable(profiler, "updateTimer", &why) : nullptr;
    if (!env || !game.hook_skip_if(env, [this](avm::ScriptObject *, uint32_t, uintptr_t *) { return m_limit && m_limit < FPS_CHECK_MIN; }, &why))
        utils::log("[fps] the game may report low FPS: {}\n", why);
}
