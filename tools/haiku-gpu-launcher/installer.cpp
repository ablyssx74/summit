// SummitGPUInstaller: what "Summit GPU" starts when the Summit browser is not installed. It asks GitHub what Summit's
// release for Haiku holds (github.com/airos-works/summit, "latest-haiku": always the newest build), asks whether to
// download it (the summit and summit_webkit packages), downloads them with the progress shown, compares their SHA-256
// with the ones GitHub gives, installs them with pkgman when the user says so, and then offers to start Summit GPU.
#include <Alert.h>
#include <Application.h>
#include <Button.h>
#include <Directory.h>
#include <Entry.h>
#include <FindDirectory.h>
#include <Json.h>
#include <LayoutBuilder.h>
#include <Path.h>
#include <Roster.h>
#include <StatusBar.h>
#include <String.h>
#include <StringView.h>
#include <Window.h>

#include <curl/curl.h>

#include <atomic>
#include <stdio.h>
#include <string.h>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

// (a test build may point these elsewhere)
#ifndef SUMMIT_RELEASE
#define SUMMIT_RELEASE "https://api.github.com/repos/airos-works/summit/releases/tags/latest-haiku"
#define SUMMIT_DOWNLOADS "https://github.com/airos-works/summit/releases/download/"
#define SUMMIT_PROTOCOLS "https"
#endif
#ifndef SUMMIT_PKGMAN
#define SUMMIT_PKGMAN "pkgman install -y"
#endif
#ifndef SUMMIT_GPU_APP
#define SUMMIT_GPU_APP "/boot/system/apps/Summit GPU"
#endif

static const char* const kSignature = "application/x-vnd.summit-gpu-installer";
static const char* const kTitle = "Summit GPU";
static const int kPackages = 2;
static const char* const kNames[kPackages] = { "summit", "summit_webkit" };

struct Package {
    std::string name, url, hash;
    off_t size = 0;
};

struct Release {
    Package package[kPackages];
    std::string version;
};

// ---- GitHub ----

static CURL* Request(const char* url) {
    CURL* curl = curl_easy_init();
    if (curl == nullptr) return nullptr;
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "summit-gpu");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, SUMMIT_PROTOCOLS);
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, SUMMIT_PROTOCOLS);
#else
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, static_cast<long>(CURLPROTO_HTTPS));
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, static_cast<long>(CURLPROTO_HTTPS));
#endif
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
    // (given up when next to nothing arrives for half a minute)
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 10L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    return curl;
}

static size_t ToString(char* data, size_t size, size_t count, void* into) {
    std::string* text = static_cast<std::string*>(into);
    if (text->size() + size * count > 4 * 1024 * 1024) return 0;
    text->append(data, size * count);
    return size * count;
}

// The two packages among the files of the release, with their addresses and checksums: of one build (the newest there is
// both of). Their versions differ ("0.1.0.git20261129.1752" and "1.10.1.git20261129.1752"): the build is the "git" part.
static bool FindPackages(const std::string& answer, Release& release) {
    BMessage whole, assets, asset;
    if (BPrivate::BJson::Parse(answer.c_str(), whole) != B_OK || whole.FindMessage("assets", &assets) != B_OK) return false;
    for (int32 i = 0; assets.FindMessage(std::to_string(i).c_str(), &asset) == B_OK; ++i) {
        BString file;
        if (asset.FindString("name", &file) != B_OK || !file.StartsWith("summit-") || !file.EndsWith("-x86_64.hpkg")) continue;
        BString version(file);
        version.Remove(0, strlen("summit-"));
        version.Truncate(version.Length() - strlen("-x86_64.hpkg"));
        if (!release.version.empty() && release.version >= version.String()) continue;
        const int32 stampAt = version.IFindFirst(".git");
        BString build;
        if (stampAt >= 0) version.CopyInto(build, stampAt, version.Length() - stampAt);
        else build = version;
        build << "-";
        Release found;
        found.version = version.String();
        int have = 0;
        for (int p = 0; p < kPackages; ++p) {
            BString start(kNames[p]);
            start << "-";
            BMessage other;
            for (int32 j = 0; assets.FindMessage(std::to_string(j).c_str(), &other) == B_OK; ++j) {
                BString name, address, digest;
                double size = 0;
                if (other.FindString("name", &name) != B_OK || !name.StartsWith(start) || !name.EndsWith("-x86_64.hpkg")
                    || (p == 0 ? name != file : name.FindFirst(build) < 0)
                    || other.FindString("browser_download_url", &address) != B_OK) continue;
                // only from Summit's own releases, and no name that could do harm in a command
                if (!address.IStartsWith(SUMMIT_DOWNLOADS) || name.FindFirst('/') >= 0 || name.FindFirst('\'') >= 0) continue;
                other.FindString("digest", &digest);
                if (digest.StartsWith("sha256:")) digest.Remove(0, 7);
                else digest = "";
                other.FindDouble("size", &size);
                found.package[p].name = name.String();
                found.package[p].url = address.String();
                found.package[p].hash = digest.ToLower().String();
                found.package[p].size = static_cast<off_t>(size);
                ++have;
                break;
            }
        }
        if (have == kPackages) release = found;
    }
    return !release.version.empty();
}

static bool AskForRelease(Release& release, std::string& problem) {
    std::string answer;
    long code = 0;
    CURL* curl = Request(SUMMIT_RELEASE);
    if (curl == nullptr) {
        problem = "libcurl could not be started.";
        return false;
    }
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, ToString);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &answer);
    const CURLcode result = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(curl);
    if (result != CURLE_OK) {
        problem = std::string("GitHub could not be reached: ") + curl_easy_strerror(result);
        return false;
    }
    if (code != 200) {
        char text[80];
        snprintf(text, sizeof(text), "GitHub answered with error %ld.", code);
        problem = text;
        return false;
    }
    if (!FindPackages(answer, release)) {
        problem = "Summit's release holds no packages for this system.";
        return false;
    }
    return true;
}

// ---- the window ----

class InstallWindow : public BWindow {
    enum {
        kMsgStatus    = 'sist',
        kMsgFile      = 'sifi',
        kMsgProgress  = 'sipr',
        kMsgChecked   = 'sick',
        kMsgVerified  = 'siok',
        kMsgFailed    = 'sifl',
        kMsgInstalled = 'sidn',
        kMsgInstall   = 'siin',
        kMsgRetry     = 'sire',
        kMsgStart     = 'sigo'
    };

public:
    InstallWindow(const Release& release)
        : BWindow(BRect(0, 0, 520, 200), "Install Summit", B_TITLED_WINDOW,
            B_AUTO_UPDATE_SIZE_LIMITS | B_NOT_ZOOMABLE | B_NOT_RESIZABLE | B_ASYNCHRONOUS_CONTROLS | B_QUIT_ON_WINDOW_CLOSE),
          fRelease(release) {
        fStatus = new BStringView("status", "");
        fFile = new BStringView("file", "");
        fBar = new BStatusBar("progress");
        fBar->SetMaxValue(100.0f);
        BFont fixed(be_fixed_font);
        fixed.SetSize(be_plain_font->Size() * 0.9f);
        const float hashWidth = fixed.StringWidth("Downloaded: ") + fixed.StringWidth("0") * 64 + 8;
        for (int p = 0; p < kPackages; ++p) {
            fName[p] = new BStringView("name", release.package[p].name.c_str());
            fExpected[p] = new BStringView("expected", "");
            fActual[p] = new BStringView("actual", "");
            fExpected[p]->SetFont(&fixed);
            fActual[p]->SetFont(&fixed);
            fExpected[p]->SetExplicitMinSize(BSize(hashWidth, B_SIZE_UNSET));
        }
        fResult = new BStringView("result", " ");
        for (BStringView* line : { fStatus, fFile, fResult }) {
            line->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));
            line->SetTruncation(B_TRUNCATE_END);     // (a long line of pkgman's does not widen the window)
            line->SetExplicitMinSize(BSize(hashWidth, B_SIZE_UNSET));
        }
        fRetry = new BButton("retry", "Try again", new BMessage(kMsgRetry));
        fInstall = new BButton("install", "Install", new BMessage(kMsgInstall));
        fStart = new BButton("start", "Start Summit GPU", new BMessage(kMsgStart));
        fClose = new BButton("close", "Cancel", new BMessage(B_QUIT_REQUESTED));
        BLayoutBuilder::Group<>(this, B_VERTICAL, 6)
            .SetInsets(14, 12, 14, 12)
            .Add(fStatus)
            .Add(fFile)
            .Add(fBar)
            .AddStrut(4)
            .Add(new BStringView("title", "SHA-256 checksums"))
            .Add(fName[0])
            .Add(fExpected[0])
            .Add(fActual[0])
            .AddStrut(2)
            .Add(fName[1])
            .Add(fExpected[1])
            .Add(fActual[1])
            .Add(fResult)
            .AddStrut(6)
            .AddGroup(B_HORIZONTAL, 8)
                .AddGlue()
                .Add(fRetry)
                .Add(fInstall)
                .Add(fStart)
                .Add(fClose)
            .End();
        fRetry->Hide();
        fStart->Hide();
        CenterOnScreen();
        StartDownload();
    }

    bool QuitRequested() override {
        if (fBusy) return false;      // (pkgman is at work)
        fCancel = true;
        Wait();
        return true;
    }

    void MessageReceived(BMessage* message) override {
        const char* text = "";
        message->FindString("text", &text);
        switch (message->what) {
            case B_SILENT_RELAUNCH:
                Activate();
                break;
            case kMsgStatus:
                fStatus->SetText(text);
                break;
            case kMsgFile:
                fFile->SetText(text);
                break;
            case kMsgProgress: {
                int64 done = 0, total = 0;
                if (message->FindInt64("done", &done) != B_OK || message->FindInt64("total", &total) != B_OK || total <= 0) break;
                char amount[64];
                snprintf(amount, sizeof(amount), "%.1f of %.1f MiB", done / 1048576.0, total / 1048576.0);
                fBar->SetTo(done * 100.0f / total, amount);
                break;
            }
            case kMsgChecked: {
                int32 p = 0;
                const char* actual = "";
                if (message->FindInt32("package", &p) == B_OK && message->FindString("actual", &actual) == B_OK && p >= 0
                    && p < kPackages) fActual[p]->SetText((std::string("Downloaded: ") + actual).c_str());
                break;
            }
            case kMsgVerified:
                fVerified = true;
                fStatus->SetText("Downloaded. Nothing is installed until you press Install.");
                fResult->SetHighUIColor(B_SUCCESS_COLOR);
                fResult->SetText("Both checksums match: the files are the ones in the release.");
                fInstall->SetEnabled(true);
                fClose->SetLabel("Close");
                break;
            case kMsgFailed: {
                fBusy = false;
                fStatus->SetText(text);
                fStatus->SetToolTip(text);
                if (message->GetBool("mismatch", false)) {
                    fResult->SetHighUIColor(B_FAILURE_COLOR);
                    fResult->SetText("A checksum does NOT match. That file was thrown away.");
                }
                fClose->SetLabel("Close");
                fClose->SetEnabled(true);
                if (fVerified) fInstall->SetEnabled(true);      // the installation failed: it can be tried again
                else if (fRetry->IsHidden(fRetry)) fRetry->Show();
                break;
            }
            case kMsgInstalled:
                fBusy = false;
                fStatus->SetText("Summit is installed.");
                fInstall->Hide();
                fStart->Show();
                fClose->SetLabel("Close");
                fClose->SetEnabled(true);
                break;
            case kMsgInstall:
                if (!fVerified) break;
                Wait();
                fBusy = true;
                fInstall->SetEnabled(false);
                fClose->SetEnabled(false);
                fStatus->SetText("Installing with pkgman" B_UTF8_ELLIPSIS);
                Start(_Install);
                break;
            case kMsgStart: {
                entry_ref ref;
                if (get_ref_for_path(SUMMIT_GPU_APP, &ref) == B_OK && be_roster->Launch(&ref) == B_OK)
                    PostMessage(B_QUIT_REQUESTED);
                else fStatus->SetText("Summit GPU could not be started. Start it from the Applications menu.");
                break;
            }
            case kMsgRetry:
                Wait();
                StartDownload();
                break;
            default:
                BWindow::MessageReceived(message);
        }
    }

private:
    void StartDownload() {
        fVerified = false;
        fCancel = false;
        fInstall->SetEnabled(false);
        if (!fRetry->IsHidden(fRetry)) fRetry->Hide();
        fClose->SetLabel("Cancel");
        fBar->Reset();
        fBar->SetMaxValue(100.0f);
        fStatus->SetText("Downloading" B_UTF8_ELLIPSIS);
        fFile->SetText("");
        fResult->SetText(" ");
        for (int p = 0; p < kPackages; ++p) {
            fExpected[p]->SetText((std::string("Expected:   ") + fRelease.package[p].hash).c_str());
            fActual[p]->SetText("Downloaded: -");
        }
        Start(_Download);
    }

    void Start(thread_func function) {
        fThread = spawn_thread(function, "summit install", B_NORMAL_PRIORITY, this);
        if (fThread >= 0) resume_thread(fThread);
    }

    void Wait() {
        if (fThread >= 0) {
            status_t result;
            wait_for_thread(fThread, &result);
            fThread = -1;
        }
    }

    // ---- what the threads do (they speak to the window only through messages) ----
    void Send(BMessage& message) {
        BMessenger(this).SendMessage(&message, static_cast<BHandler*>(nullptr), 500000);
    }

    void Say(uint32 what, const char* text) {
        BMessage message(what);
        message.AddString("text", text);
        Send(message);
    }

    off_t Total() const {
        off_t total = 0;
        for (const Package& package : fRelease.package) total += package.size;
        return total;
    }

    void Progress(off_t done) {
        BMessage message(kMsgProgress);
        message.AddInt64("done", done);
        message.AddInt64("total", Total());
        Send(message);
    }

    static size_t _ToFile(char* data, size_t size, size_t count, void* into) {
        return fwrite(data, size, count, static_cast<FILE*>(into));
    }

    static int _Progress(void* data, curl_off_t, curl_off_t done, curl_off_t, curl_off_t) {
        InstallWindow* window = static_cast<InstallWindow*>(data);
        const bigtime_t now = system_time();
        if (done > 0 && now - window->fLastProgress > 100000) {
            window->fLastProgress = now;
            window->Progress(window->fBefore + done);
        }
        return window->fCancel ? 1 : 0;
    }

    static std::string Sha256(const std::string& path) {
        // (the path is made here, from a name that holds no quote)
        const std::string command = "sha256sum '" + path + "' 2>/dev/null";
        char line[256] = "";
        FILE* pipe = popen(command.c_str(), "r");
        if (pipe == nullptr) return "";
        if (fgets(line, sizeof(line), pipe) == nullptr) line[0] = '\0';
        pclose(pipe);
        const std::string text(line);
        return text.size() > 64 && text[64] == ' ' ? text.substr(0, 64) : "";
    }

    static int32 _Download(void* data) {
        static_cast<InstallWindow*>(data)->Download();
        return 0;
    }

    void Download() {
        for (const Package& package : fRelease.package) {
            if (package.hash.size() != 64) {
                Say(kMsgFailed, "GitHub gives no checksum for a package: nothing was downloaded.");
                return;
            }
        }
        BPath folder;
        if (find_directory(B_USER_CACHE_DIRECTORY, &folder) != B_OK || folder.Append("summit_gpu") != B_OK
            || create_directory(folder.Path(), 0755) != B_OK || strchr(folder.Path(), '\'') != nullptr) {
            Say(kMsgFailed, "There is no folder to download into.");
            return;
        }
        fFolder = folder.Path();
        fBefore = 0;
        for (int p = 0; p < kPackages; ++p) {
            const Package& package = fRelease.package[p];
            Say(kMsgFile, package.name.c_str());
            const std::string path = fFolder + "/" + package.name;
            const std::string part = path + ".part";
            unlink(part.c_str());
            std::string actual = Sha256(path);
            // (one that is already here and right is not fetched again)
            const bool fetch = actual != package.hash;
            if (fetch) {
                FILE* file = fopen(part.c_str(), "wb");
                if (file == nullptr) {
                    Say(kMsgFailed, "The file could not be made.");
                    return;
                }
                CURL* curl = Request(package.url.c_str());
                CURLcode result = CURLE_FAILED_INIT;
                long code = 0;
                if (curl != nullptr) {
                    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, _ToFile);
                    curl_easy_setopt(curl, CURLOPT_WRITEDATA, file);
                    curl_easy_setopt(curl, CURLOPT_MAXFILESIZE, 512L * 1024 * 1024);
                    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, _Progress);
                    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, this);
                    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
                    result = curl_easy_perform(curl);
                    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
                    curl_easy_cleanup(curl);
                }
                const bool written = fclose(file) == 0;
                if (fCancel || result != CURLE_OK || code != 200 || !written) {
                    unlink(part.c_str());
                    if (!fCancel) {
                        const std::string text = std::string("The download failed: ")
                            + (result != CURLE_OK ? curl_easy_strerror(result) : "the file could not be fetched or written");
                        Say(kMsgFailed, text.c_str());
                    }
                    return;
                }
                Say(kMsgStatus, "Checking the checksum" B_UTF8_ELLIPSIS);
                actual = Sha256(part);
            }
            BMessage checked(kMsgChecked);
            checked.AddInt32("package", p);
            checked.AddString("actual", actual.empty() ? "(could not be worked out)" : actual.c_str());
            Send(checked);
            if (actual != package.hash || (fetch && rename(part.c_str(), path.c_str()) != 0)) {
                unlink(part.c_str());
                BMessage failed(kMsgFailed);
                failed.AddString("text", "The download was not accepted.");
                failed.AddBool("mismatch", actual != package.hash);
                Send(failed);
                return;
            }
            fBefore += package.size;
            Progress(fBefore);
            Say(kMsgStatus, "Downloading" B_UTF8_ELLIPSIS);
        }
        BMessage done(kMsgVerified);
        Send(done);
    }

    static int32 _Install(void* data) {
        static_cast<InstallWindow*>(data)->Install();
        return 0;
    }

    void Install() {
        std::string command = SUMMIT_PKGMAN;
        for (const Package& package : fRelease.package) {
            const std::string path = fFolder + "/" + package.name;
            // (they may have lain there a while)
            if (Sha256(path) != package.hash) {
                Say(kMsgFailed, "A file has changed since it was checked: nothing was installed.");
                return;
            }
            command += " '" + path + "'";
        }
        // (nothing to read from: should pkgman have a question, it fails instead of waiting for an answer)
        command += " 2>&1 </dev/null";
        FILE* pipe = popen(command.c_str(), "r");
        if (pipe == nullptr) {
            Say(kMsgFailed, "pkgman could not be started.");
            return;
        }
        char line[512];
        std::string last;
        while (fgets(line, sizeof(line), pipe) != nullptr) {
            BString text(line);
            text.RemoveSet("\r\n");
            text.Trim();
            if (text.Length() > 0) {
                last = text.String();
                Say(kMsgFile, text.String());
            }
        }
        const int status = pclose(pipe);
        if (status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
            for (const Package& package : fRelease.package)      // (pkgman has its own copies)
                unlink((fFolder + "/" + package.name).c_str());
            Say(kMsgInstalled, "");
        } else {
            const std::string text = "pkgman could not install it: " + last;
            Say(kMsgFailed, text.c_str());
        }
    }

    const Release fRelease;
    BStringView *fStatus, *fFile, *fResult;
    BStringView* fName[kPackages];
    BStringView* fExpected[kPackages];
    BStringView* fActual[kPackages];
    BStatusBar* fBar;
    BButton *fRetry, *fInstall, *fStart, *fClose;
    std::string fFolder;
    off_t fBefore = 0;               // bytes of the packages fetched before the present one
    bool fVerified = false;
    std::atomic<bool> fCancel { false };
    std::atomic<bool> fBusy { false };
    bigtime_t fLastProgress = 0;
    thread_id fThread = -1;
};

// ---- the application ----

class InstallerApp : public BApplication {
    enum { kMsgAnswer = 'sian' };

public:
    InstallerApp() : BApplication(kSignature) {}

    void ReadyToRun() override {
        std::string problem;
        if (!AskForRelease(fRelease, problem)) {
            BString text("Summit GPU needs the Summit browser, which is not installed.\n\n");
            text << problem.c_str() << "\n\nSummit can also be fetched by hand from github.com/airos-works/summit/releases "
                "(the summit and summit_webkit packages).";
            (new BAlert(kTitle, text.String(), "OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT))
                ->Go(new BInvoker(new BMessage(B_QUIT_REQUESTED), this));
            return;
        }
        off_t total = 0;
        for (const Package& package : fRelease.package) total += package.size;
        BString text;
        text.SetToFormat("Summit GPU needs the Summit browser, which is not installed.\n\nDownload it from Summit's releases on "
            "GitHub (airos-works/summit, %.0f MiB)? The checksums are checked, and it is installed only when you say so. "
            "pkgman may fetch other packages that Summit needs.", total / 1048576.0);
        BAlert* alert = new BAlert(kTitle, text.String(), "Cancel", "Download", nullptr, B_WIDTH_AS_USUAL, B_INFO_ALERT);
        alert->SetShortcut(0, B_ESCAPE);
        alert->Go(new BInvoker(new BMessage(kMsgAnswer), this));
    }

    void MessageReceived(BMessage* message) override {
        if (message->what != kMsgAnswer) {
            BApplication::MessageReceived(message);
            return;
        }
        int32 which = 0;
        if (message->FindInt32("which", &which) != B_OK || which != 1) {
            PostMessage(B_QUIT_REQUESTED);
            return;
        }
        (new InstallWindow(fRelease))->Show();
    }

private:
    Release fRelease;
};

int main() {
    curl_global_init(CURL_GLOBAL_DEFAULT);
    {
        InstallerApp app;
        app.Run();
    }
    curl_global_cleanup();
    return 0;
}
