#ifndef FRAME_LIMITER_H
#define FRAME_LIMITER_H

#include <cstdint>

#include "avm.h"

class Darkorbit;

// Limits the game's frame rate (stage.frameRate, the player then renders less) to what the bot
// client asks for: the bot's "Max FPS in-game" setting, and a low rate while the browser window is
// hidden. Flash's timers and sockets don't depend on the frame rate, so the game stays connected
// and answers the server as fast as before. Everything runs on the game thread.
//
// What else depends on it, while limited:
//  - the bot's calls run on a game frame: at a low rate a Flash timer runs them between the
//    frames, so a call doesn't wait for the next frame (a second at 1 FPS);
//  - below 10 FPS the game's own FPS check lowers the graphics quality for the rest of the session
//    and opens a help window about low performance: skipped at such a limit.
class FrameLimiter
{
public:
    explicit FrameLimiter(Darkorbit &game) : m_game(game) { }

    // a new game (app: its root display object), or none
    void reset(avm::ScriptObject *app = nullptr);

    // Applies the limit (0: none), and keeps it: the game sets its own rate at times. On a game frame
    // only (see Darkorbit::on_pump). Calls into the VM: a collection may uninstall us meanwhile, the caller must check that afterwards.
    void update(uint32_t limit);

private:
    bool resolve();
    bool read_rate(double *rate);
    bool fail(const char *why);      // logs the reason, always false: no limit for this game
    void start_pump();
    void stop_pump();
    void skip_fps_check();

    avm::ScriptObject *m_app = nullptr;
    avm::Multiname *m_stage_mn = nullptr;     // public DisplayObject.stage
    avm::Multiname *m_rate_mn = nullptr;      // public Stage.frameRate
    bool m_failed = false;

    uint32_t m_limit = 0;         // the limit applied now
    double m_set_rate = 0;        // the last limited rate we set (0: never limited)
    double m_game_rate = 60;      // the rate the game set itself
    uint64_t m_checked_ms = 0;

    // Running while limited to a low rate. Flash keeps a running timer alive, and only a running
    // one: forgotten when it's stopped, the next limit makes a new one.
    avm::ScriptObject *m_timer = nullptr;
    bool m_pump_hooked = false;
    bool m_pump_failed = false;
    bool m_check_skipped = false;

    Darkorbit &m_game;
};

#endif // FRAME_LIMITER_H
