#ifndef BOT_CLIENT_H
#define BOT_CLIENT_H
#include <memory>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <functional>
#include <initializer_list>
#include <string>
#include <string_view>
#include <atomic>
#include <cstdint>
#include <vector>
#include "proc_util.h"
#include "read_cache.h"
#include "flash_ipc.h"
#include "flash_ipc_client.h"

class SockIpc;

struct JsonParam
{
    const char *key;
    std::string_view value;
};

// What became of a command to the browser
enum class BrowserRequest { OK, NOT_SENT, REJECTED, NO_ACK };

class BotClient
{
public:
    BotClient();
    ~BotClient();

    void SetCredentials(const std::string &sid, const std::string &url)
    {
        std::lock_guard<std::recursive_mutex> lock(m_browser_mutex);
        m_sid = sid;
        m_url = url;
    }

    void Refresh();
    void LaunchBrowser();
    // stops the browser for good (JVM shutdown)
    void Shutdown();

    void SetPid(int pid) { m_browser_pid = pid; }
    void SetFlashPid(int pid)
    {
        m_flash_pid = pid;
        read_cache::Invalidate();
    }
    inline int Pid() const { return m_browser_pid; }
    inline int FlashPid() const { return m_flash_pid; }

    bool IsValid();

    // |reply| receives the value of a "<id>|ok|<value>" answer (empty for a plain "<id>|ok")
    bool SendBrowserCommand(const std::string &cmd, std::initializer_list<JsonParam> params = {}, int ack_timeout_ms = 0,
                            std::string *reply = nullptr);
    void ToggleBrowserVisibility(bool visible);
    // Frame rate limit of the game, 0: none. While the browser window is hidden the game runs at
    // HIDDEN_MAX_FPS (or at this limit if it's lower).
    void SetMaxFps(int fps) { m_max_fps = fps > 0 ? fps : 0; }

    // returns true if the command was successfully processed by flash
    bool SendFlashCommand(const flash_ipc::Message &message, flash_ipc::Message *response = nullptr);

    bool RefineOre(uintptr_t refine_util, uint32_t ore, uint32_t amount);
    bool SendNotification(uintptr_t screen_manager, const std::string &name, const std::vector<uintptr_t> &args);
    bool UseItem(const std::string &name, uint8_t type, uint8_t bar);
    uintptr_t CallMethod(uintptr_t obj, uint32_t index, const std::vector<uintptr_t> &args);
    // Queued for the game thread, without waiting for it to run (or for its result): true if queued
    bool CallMethodAsync(uintptr_t obj, uint32_t index, const std::vector<uintptr_t> &args);
    int CheckMethodSignature(uintptr_t object, uint32_t index, bool check_name, const std::string &sig);

    // Input. Never waits: queued, and sent in order by the input thread, so the bot's tick doesn't
    // wait for X11 round trips, browser answers, typing, or the pauses between the actions.
    // The key click of the bot (keyClick): the game's own key handler, through flash ipc. Right
    // away, not queued (it doesn't wait for the game)
    void KeyClick(uint32_t key);
    // typed through the browser; what's queued after it waits until the last character is typed
    void SendText(const std::string &text);
    void MouseClick(int32_t x, int32_t y);
    void MouseMove(int32_t x, int32_t y);
    void MouseDown(int32_t x, int32_t y);
    void MouseUp(int32_t x, int32_t y);
    // batch of native actions (eu.darkbot.api.utils.NativeAction), 50 ms apart
    void PostActions(std::vector<uint64_t> actions);
    // paste text with optional before/after actions
    void PasteText(const std::string &text, const std::vector<uint64_t> &actions);

    // testing helper - show a red dot at the virtual cursor position
    void EnableCursorMarker(bool enable);
    // x/y in window pixels
    void UpdateCursorMarker(int32_t x, int32_t y);

    // utility templates that are used by JNI wrapper; keep public so the JNI code can call them

    // At most 1 ms old (read_cache.h)
    template <typename T>
    T Read(uintptr_t address)
    {
        T r;
        if (read_cache::Read(m_flash_pid, address, &r, sizeof(T)) != static_cast<ssize_t>(sizeof(T)))
            return T{};
        return r;
    }

    // Read from the process now, for a compare and write (replace*)
    template <typename T>
    T ReadNow(uintptr_t address)
    {
        T r;
        if (ProcUtil::ReadMemoryBytes(m_flash_pid, address, &r, sizeof(T)) != static_cast<ssize_t>(sizeof(T)))
            return T{};
        return r;
    }

    template <typename T>
    bool Write(uintptr_t address, T value)
    {
        ssize_t n = ProcUtil::WriteMemoryBytes(m_flash_pid, address, &value, sizeof(T));
        read_cache::Invalidate();
        return n == static_cast<ssize_t>(sizeof(T));
    }

    std::vector<uintptr_t> QueryMemory(const uint8_t *query, size_t size, size_t amount)
    {
        if (m_flash_pid < 0 && !find_flash_process())
        {
            return { };
        }
        return ProcUtil::QueryMemory(m_flash_pid, query, size, amount);
    }

private:
    std::unique_ptr<SockIpc> m_browser_ipc;
    uint32_t m_browser_cmd_id = 0;

    std::string m_sid;
    std::string m_url;
    std::string m_browser_ipc_path;

    // flash ipc (shared memory created by do_lib inside the flash process)
    FlashIpcClient m_flash_ipc;

    std::atomic<int> m_browser_pid { -1 }, m_flash_pid { -1 };

    uint64_t m_last_launch_ms = 0;
    // lib/darkbot_browser_linux.AppImage at the last check (browser_file_ready)
    enum class BrowserFile { UNKNOWN, READY, MISSING, WRONG_VERSION };
    BrowserFile m_browser_file = BrowserFile::UNKNOWN;
    bool m_launched_with_fuse = false;
    bool m_want_browser = false; // createWindow was called: keep the browser running
    bool m_force_extract_and_run = false;
    uint64_t m_last_flash_scan_ms = 0;

    // browser window pixels per game coordinate (HiDPI), see browser_scale()
    std::atomic<double> m_browser_scale { 1.0 };
    std::atomic<uint64_t> m_browser_scale_ms { 0 }; // last query, 0 = query again

    // browser lifecycle + browser socket (recursive: restart paths call each other)
    std::recursive_mutex m_browser_mutex;

    // Input thread: runs the queued input in order. Started with the first input, never ends.
    std::mutex m_input_mutex;
    std::condition_variable m_input_cv;
    std::deque<std::function<void()>> m_input_queue;
    bool m_input_thread_started = false;
    void post_input(std::function<void()> job);
    void input_loop();

    // The input thread's own connection to the browser, so a command waiting for its answer (text
    // being typed) never holds up the other one (m_browser_ipc: refresh, setSize).
    // m_input_path: the socket of the running browser (empty: none), set with m_browser_ipc_path.
    std::mutex m_input_path_mutex;
    std::string m_input_path;
    void set_input_path(const std::string &path);
    std::unique_ptr<SockIpc> m_input_ipc;  // input thread only
    std::string m_input_ipc_path;          // input thread only: the socket it's connected to
    uint32_t m_input_cmd_id = 0;           // input thread only
    BrowserRequest input_browser_command(const std::string &cmd, std::initializer_list<JsonParam> params = {},
                                         int ack_timeout_ms = 0, std::string *reply = nullptr);

    // any thread (flash ipc is locked)
    bool flash_key_click(uint32_t key);
    // input thread only
    bool flash_mouse_click(int32_t x, int32_t y);
    void key_click(uint32_t key);
    void key_down(uint32_t key);
    void key_up(uint32_t key);
    bool type_text(const std::string &text);
    void mouse_click(int32_t x, int32_t y);
    void mouse_move(int32_t x, int32_t y);
    void mouse_down(int32_t x, int32_t y);
    void mouse_up(int32_t x, int32_t y);
    void mouse_scroll(int32_t x, int32_t y, int32_t delta);
    void run_actions(const std::vector<uint64_t> &actions);
    void paste_text(const std::vector<uint64_t> &before, const std::string &text, const std::vector<uint64_t> &after);

    std::atomic<int> m_max_fps { 0 };               // the bot's setting, 0: none
    std::atomic<bool> m_browser_hidden { false };
    uint64_t m_hidden_check_ms = 0;
    int max_fps();

    std::atomic<bool> m_last_valid { false };
    bool check_valid();

    bool find_flash_process();
    void reset();

    bool browser_alive();
    bool browser_file_ready();
    void kill_browser(bool reap_async = true);
    void restart_browser(const char *reason);
    bool maybe_relaunch_browser();

    // helpers for browser IPC
    bool ensure_browser_ipc_connected();
    double browser_scale();  // input thread only
};


#endif /* BOT_CLIENT_H */
