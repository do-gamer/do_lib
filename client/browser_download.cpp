#include "browser_download.h"

#include <cstdlib>
#include <mutex>

#include "utils.h"

// client/java/tanos/BrowserDownload.java compiled, see cmake/embed_class.cmake
extern const unsigned char browser_download_class[];
extern const size_t browser_download_class_size;

namespace
{
    constexpr const char *CLASS_NAME = "tanos/BrowserDownload";
    constexpr const char *FILE_NAME = "darkbot_browser_linux.AppImage";

    std::mutex g_mutex;
    JavaVM *g_vm = nullptr;
    jclass g_class = nullptr;     // global reference
    jobject g_download = nullptr; // global reference, the window of this session
    bool g_unavailable = false;   // the class couldn't be defined (logged once)

    // JNIEnv of the calling thread, attached to the JVM for the call if it's a native thread.
    class Env
    {
    public:
        Env()
        {
            if (!g_vm)
                return;
            void *env = nullptr;
            jint r = g_vm->GetEnv(&env, JNI_VERSION_1_6);
            if (r == JNI_EDETACHED)
            {
                if (g_vm->AttachCurrentThreadAsDaemon(&env, nullptr) != JNI_OK)
                    return;
                m_attached = true;
            }
            else if (r != JNI_OK)
            {
                return;
            }
            m_env = static_cast<JNIEnv *>(env);
            // local references of the calls are released when done (callers like IsValid
            // run for a long time in one native frame of the bot)
            if (m_env->PushLocalFrame(16) != 0)
            {
                m_env->ExceptionClear();
                m_env = nullptr;
            }
        }
        ~Env()
        {
            if (m_env)
                m_env->PopLocalFrame(nullptr);
            if (m_attached)
                g_vm->DetachCurrentThread();
        }
        Env(const Env &) = delete;
        Env &operator=(const Env &) = delete;

        JNIEnv *get() const { return m_env; }

    private:
        JNIEnv *m_env = nullptr;
        bool m_attached = false;
    };

    std::string to_string(JNIEnv *env, jstring str)
    {
        if (!str)
            return {};
        const char *chars = env->GetStringUTFChars(str, nullptr);
        if (!chars)
            return {};
        std::string s(chars);
        env->ReleaseStringUTFChars(str, chars);
        return s;
    }

    // Logs and clears a pending Java exception; true if there was one.
    bool failed(JNIEnv *env, const char *what)
    {
        if (!env->ExceptionCheck())
            return false;
        jthrowable ex = env->ExceptionOccurred();
        env->ExceptionClear();

        std::string text = "unknown error";
        jclass object = env->FindClass("java/lang/Object");
        jmethodID to_string_id = object ? env->GetMethodID(object, "toString", "()Ljava/lang/String;") : nullptr;
        if (ex && to_string_id)
        {
            auto str = static_cast<jstring>(env->CallObjectMethod(ex, to_string_id));
            if (env->ExceptionCheck())
                env->ExceptionClear();
            else
                text = to_string(env, str);
        }
        env->ExceptionClear();
        utils::log("[BrowserDownload] {} failed: {}\n", what, text);
        return true;
    }

    // BrowserDownload.log(String): a line for the Tanos log
    void JNICALL java_log(JNIEnv *env, jclass, jstring line)
    {
        utils::log("[BrowserDownload] {}\n", to_string(env, line));
    }

    // Defines the class from its bytes in a class loader of its own (nothing in the bot's
    // class path can clash with it) and registers its native log method.
    bool define_class(JNIEnv *env)
    {
        if (g_class)
            return true;
        if (g_unavailable)
            return false;

        jclass url = env->FindClass("java/net/URL");
        jclass loader_class = url ? env->FindClass("java/net/URLClassLoader") : nullptr;
        jmethodID loader_init = loader_class ? env->GetMethodID(loader_class, "<init>", "([Ljava/net/URL;)V") : nullptr;
        jobjectArray no_urls = loader_init ? env->NewObjectArray(0, url, nullptr) : nullptr;
        jobject loader = no_urls ? env->NewObject(loader_class, loader_init, no_urls) : nullptr;
        jclass cls = loader ? env->DefineClass(CLASS_NAME, loader, reinterpret_cast<const jbyte *>(browser_download_class),
                                               static_cast<jsize>(browser_download_class_size)) : nullptr;
        if (failed(env, "defining the download window class") || !cls)
        {
            g_unavailable = true;
            return false;
        }

        JNINativeMethod natives[] = {
            { const_cast<char *>("log"), const_cast<char *>("(Ljava/lang/String;)V"), reinterpret_cast<void *>(&java_log) },
        };
        jint registered = env->RegisterNatives(cls, natives, 1);
        if (failed(env, "registering the download window's log") || registered != 0)
        {
            g_unavailable = true;
            return false;
        }

        g_class = static_cast<jclass>(env->NewGlobalRef(cls));
        return g_class != nullptr;
    }

    std::string release_url(const char *path)
    {
        return utils::format("{}/{}v{}", BROWSER_RELEASES_URL, path, API_VERSION);
    }
}

void browser_download::Init(JavaVM *vm)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_vm = vm;
}

void browser_download::Request(const std::string &target, bool missing)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_download || g_unavailable)
        return;

    Env e;
    JNIEnv *env = e.get();
    if (!env || !define_class(env))
        return;

    // The release of this version, or the file's own URL (build.sh --browser-url): no page then
    std::string url = BROWSER_DOWNLOAD_URL;
    std::string page;
    if (url.empty())
    {
        url = release_url("download/") + "/" + FILE_NAME;
        page = release_url("tag/");
    }
    // TANOS_BROWSER_URL: another source for the file (mirror, tests); it's verified the same way
    const char *url_override = getenv("TANOS_BROWSER_URL");
    if (url_override && *url_override)
        url = url_override;
    std::string version = utils::format("v{}", API_VERSION);

    jmethodID start = env->GetStaticMethodID(g_class, "start",
        "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Z)Ltanos/BrowserDownload;");
    if (failed(env, "finding the download window") || !start)
    {
        g_unavailable = true;
        return;
    }

    jobject download = env->CallStaticObjectMethod(g_class, start,
        env->NewStringUTF(url.c_str()), env->NewStringUTF(page.c_str()), env->NewStringUTF(target.c_str()),
        env->NewStringUTF(BROWSER_APPIMAGE_SHA256), env->NewStringUTF(version.c_str()), static_cast<jboolean>(missing));
    if (failed(env, "opening the download window") || !download)
    {
        g_unavailable = true;
        return;
    }
    g_download = env->NewGlobalRef(download);
}

void browser_download::FileReady()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_download)
        return;

    Env e;
    JNIEnv *env = e.get();
    if (!env)
        return;
    jmethodID file_ready = env->GetMethodID(g_class, "fileReady", "()V");
    if (file_ready)
        env->CallVoidMethod(g_download, file_ready);
    failed(env, "closing the download window");
}
