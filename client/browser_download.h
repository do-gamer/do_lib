#ifndef BROWSER_DOWNLOAD_H
#define BROWSER_DOWNLOAD_H

#include <jni.h>
#include <string>

/**
 * Downloads the browser AppImage of this build from the GitHub release of its version, in a
 * window of the bot's JVM with the progress and buttons to stop it or to download the file
 * manually (client/java/tanos/BrowserDownload.java, built into this library).
 */
namespace browser_download
{
    // From JNI_OnLoad.
    void Init(JavaVM *vm);

    // The browser file |target| (absolute path) is missing (|missing|) or of another version:
    // opens the download window, once per session (a window closed by the user stays closed,
    // the bot keeps checking the file).
    void Request(const std::string &target, bool missing);

    // The browser file is the right one now (downloaded, or copied by the user): closes the
    // download window if it's open.
    void FileReady();
}

#endif /* BROWSER_DOWNLOAD_H */
