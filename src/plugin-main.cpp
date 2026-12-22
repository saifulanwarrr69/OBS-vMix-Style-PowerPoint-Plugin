#include <obs-module.h>
#include <obs-frontend-api.h>
#include <util/platform.h>

#include <QWidget>
#include <QTabWidget>
#include <QListWidget>
#include <QPushButton>
#include <QCheckBox>
#include <QLineEdit>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QMainWindow>
#include <QIcon>
#include <QPixmap>
#include <QImage>
#include <QImageReader>
#include <QApplication>
#include <QKeyEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QFile>
#include <QDir>
#include <QStandardPaths>
#include <QTimer>
#include <QRegularExpression>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <oleauto.h>
#include <string>
#include <vector>
#include <map>
#include <filesystem>
#include <algorithm>
#include <thread>
#include <atomic>
#include <fstream>
#include <mutex>
#include <functional>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-vmix-ppt", "en-US")

namespace fs = std::filesystem;

static const char* CANVA_SOURCE_NAME = "Canva Live (Auto)";

struct ppt_source_data;
static ppt_source_data* g_activeSource = nullptr;
static std::vector<ppt_source_data*> g_allSources;
static std::mutex g_sourcesMtx;
static HHOOK g_keyboardHook = NULL;
static bool g_pointerEnabled = true;
static std::atomic<bool> g_watcherRunning{false};
static std::thread g_watcherThread;
static std::atomic<uint64_t> g_loadGeneration{0};
static std::atomic<uint64_t> g_lastNavTick{0};

void ppt_next_slide();
void ppt_prev_slide();
void ppt_reload_current();
void ppt_switch_file(const std::string& utf8Path);
void ppt_load_canva_url(const std::string& url);
void ppt_exit_canva_mode();
void ppt_clear_active_source();
void ppt_video_control(int action); // 0 = Play/Resume, 1 = Pause, 2 = Stop

static void TriggerDebounceNav(bool isNext) {
    uint64_t now = GetTickCount64();
    uint64_t prev = g_lastNavTick.load();
    if (now - prev < 90) return;
    g_lastNavTick.store(now);
    if (isNext) {
        QMetaObject::invokeMethod(qApp, []() { ppt_next_slide(); }, Qt::QueuedConnection);
    } else {
        QMetaObject::invokeMethod(qApp, []() { ppt_prev_slide(); }, Qt::QueuedConnection);
    }
}

LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && g_pointerEnabled && (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
        KBDLLHOOKSTRUCT* pKey = (KBDLLHOOKSTRUCT*)lParam;
        if (pKey->vkCode == VK_NEXT || pKey->vkCode == VK_RIGHT) {
            TriggerDebounceNav(true);
            return 1;
        } else if (pKey->vkCode == VK_PRIOR || pKey->vkCode == VK_LEFT) {
            TriggerDebounceNav(false);
            return 1;
        }
    }
    return CallNextHookEx(g_keyboardHook, nCode, wParam, lParam);
}

class PptControllerWidget : public QWidget {
public:
    QTabWidget* tabWidget;
    QListWidget* thumbnailList;
    QListWidget* playlistWidget;
    QLineEdit* canvaUrlInput;
    QLabel* statusLabel;
    QLabel* activePreviewLabel;
    QLabel* nextPreviewLabel;
    QPushButton* btnPointer;
    QPushButton* btnBlackout;
    QPushButton* btnReload;

    QWidget* videoControlBar;
    QPushButton* btnVideoPlay;
    QPushButton* btnVideoPause;
    QPushButton* btnVideoStop;
    QCheckBox* chkAutoPlayVideo;

    QStringList savedPlaylist;

    PptControllerWidget(QWidget* parent = nullptr);
    bool eventFilter(QObject* watched, QEvent* event) override;
    void clearThumbnails();
    void appendThumbnail(const std::string& imagePath, int index);
    void loadThumbnails(const std::vector<std::string>& imagePaths, const std::vector<bool>& hasVideo);
    void updateDualPreview(const std::vector<std::string>& imagePaths, int currentIndex);
    void setSelectedIndex(int index);
    void setStatusText(const QString& text);
    void setVideoBarVisible(bool visible);
    void setAutoPlayChecked(bool checked);
    void setCanvaModeUI(const QString& url);

    void addFileToPlaylist(const QString& filePath, bool autoSave = true);
    void removeSelectedPlaylistItem();
    void clearPlaylist();
    void clearAllCache();
    void refreshPlaylistUI(const QString& activePath = QString());
    void savePlaylistToDisk();
    void loadPlaylistFromDisk();
};

static PptControllerWidget* g_dock = nullptr;

struct ppt_source_data {
    obs_source_t* source;
    gs_texture_t* static_texture = nullptr;
    uint32_t static_cx = 1920;
    uint32_t static_cy = 1080;

    // Child Media Source (ffmpeg_source) untuk video lokal .pptx
    std::atomic<obs_source_t*> video_source{nullptr};
    std::string active_video_path;
    std::atomic<bool> is_video_playing{false};
    std::mutex video_mtx;

    // Status Mode Canva (menggunakan source publik "Canva Live (Auto)")
    std::string canva_url;
    std::atomic<bool> is_canva_mode{false};
    std::mutex browser_mtx;

    std::vector<std::string> slide_paths;
    std::vector<bool> slide_has_video;
    std::vector<std::string> slide_video_paths;
    std::mutex paths_mtx;

    std::string current_ppt_file;
    uint64_t last_write_time = 0;
    int current_index = 0;
    std::atomic<bool> is_blackout{false};
    bool auto_play_video = true;
    bool is_pdf_file = false;
};

// Callback penerusan audio dari child ffmpeg_source ke Audio Mixer OBS milik parent source
// Menggunakan AUDIO_FORMAT_FLOAT_PLANAR dan tanpa mengunci mutex agar aman saat Record dimulai
static void PptVideoAudioCallback(void* param, obs_source_t* source, const struct audio_data* audio_data, bool muted) {
    UNUSED_PARAMETER(source);
    auto* data = static_cast<ppt_source_data*>(param);
    if (!data || !data->source || !data->is_video_playing.load() || data->is_blackout.load() || muted || !audio_data) return;

    struct obs_source_audio out = {};
    for (int i = 0; i < MAX_AV_PLANES; i++) {
        out.data[i] = audio_data->data[i];
    }
    out.frames = audio_data->frames;
    out.timestamp = audio_data->timestamp;
    out.format = AUDIO_FORMAT_FLOAT_PLANAR;

    audio_t* obs_audio = obs_get_audio();
    if (obs_audio) {
        const struct audio_output_info* info = audio_output_get_info(obs_audio);
        if (info) {
            out.samples_per_sec = info->samples_per_sec;
            out.speakers = info->speakers;
        }
    }
    obs_source_output_audio(data->source, &out);
}

static void SetCanvaPublicSourceVisible(bool visible, const std::string& urlToLoad = "") {
    obs_source_t* sceneSource = obs_frontend_get_current_scene();
    if (!sceneSource) return;

    obs_scene_t* scene = obs_scene_from_source(sceneSource);
    if (!scene) {
        obs_source_release(sceneSource);
        return;
    }

    obs_sceneitem_t* item = obs_scene_find_source(scene, CANVA_SOURCE_NAME);
    obs_source_t* browserSrc = obs_get_source_by_name(CANVA_SOURCE_NAME);

    if (visible && !urlToLoad.empty()) {
        if (!browserSrc) {
            obs_data_t* settings = obs_data_create();
            obs_data_set_string(settings, "url", urlToLoad.c_str());
            obs_data_set_int(settings, "width", 1920);
            obs_data_set_int(settings, "height", 1080);
            obs_data_set_bool(settings, "shutdown", false);
            obs_data_set_bool(settings, "restart_when_active", false);
            obs_data_set_bool(settings, "reroute_audio", true);

            browserSrc = obs_source_create("browser_source", CANVA_SOURCE_NAME, settings, nullptr);
            obs_data_release(settings);

            if (browserSrc) {
                obs_source_set_monitoring_type(browserSrc, OBS_MONITORING_TYPE_MONITOR_AND_OUTPUT);
                obs_source_set_audio_mixers(browserSrc, 0x3F);
            }
        } else {
            obs_data_t* settings = obs_source_get_settings(browserSrc);
            obs_data_set_string(settings, "url", urlToLoad.c_str());
            obs_data_set_bool(settings, "reroute_audio", true);
            obs_source_update(browserSrc, settings);
            obs_data_release(settings);

            obs_source_set_monitoring_type(browserSrc, OBS_MONITORING_TYPE_MONITOR_AND_OUTPUT);
            obs_source_set_audio_mixers(browserSrc, 0x3F);
        }

        if (browserSrc) {
            obs_source_set_muted(browserSrc, false);
            if (!item) item = obs_scene_add(scene, browserSrc);
        }
        if (item) {
            obs_sceneitem_set_visible(item, true);
        }
    } else {
        if (item) {
            obs_sceneitem_set_visible(item, false);
        }
        if (browserSrc) {
            obs_source_set_muted(browserSrc, true);
        }
    }

    if (browserSrc) obs_source_release(browserSrc);
    obs_source_release(sceneSource);
}

static uint64_t GetFileLastWriteTime(const std::string& utf8Path) {
    if (utf8Path.empty()) return 0;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, NULL, 0);
    if (wlen <= 1) return 0;
    std::wstring wPath(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, &wPath[0], wlen);
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (GetFileAttributesExW(wPath.c_str(), GetFileExInfoStandard, &fad)) {
        ULARGE_INTEGER uli;
        uli.LowPart = fad.ftLastWriteTime.dwLowDateTime;
        uli.HighPart = fad.ftLastWriteTime.dwHighDateTime;
        return uli.QuadPart;
    }
    return 0;
}

static std::wstring SanitizeFolderName(const std::wstring& name) {
    std::wstring clean = name;
    const std::wstring invalidChars = L"\\/:*?\"<>|";
    for (wchar_t& ch : clean) {
        if (invalidChars.find(ch) != std::wstring::npos || ch == L' ') ch = L'_';
    }
    if (clean.length() > 40) clean = clean.substr(0, 40);
    return clean;
}

static std::wstring GetCacheDirForFile(const std::string& utf8Path, uint64_t modTime) {
    wchar_t tempPath[MAX_PATH];
    GetTempPathW(MAX_PATH, tempPath);

    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, NULL, 0);
    std::wstring wFullPath(wlen > 0 ? wlen - 1 : 0, 0);
    if (wlen > 1) MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, &wFullPath[0], wlen);

    std::wstring baseName = SanitizeFolderName(fs::path(wFullPath).stem().wstring());
    std::size_t pathHash = std::hash<std::string>{}(utf8Path) % 1000000;
    std::wstring folderName = baseName + L"_" + std::to_wstring(pathHash);
    std::wstring cacheDir = std::wstring(tempPath) + L"obs_vmix_ppt_cache\\" + folderName;

    fs::path metaFile = fs::path(cacheDir) / L"meta.txt";
    std::string expectedMeta = std::to_string(modTime);
    if (fs::exists(metaFile)) {
        std::ifstream ifs(metaFile);
        std::string savedMeta;
        std::getline(ifs, savedMeta);
        ifs.close();
        if (savedMeta != expectedMeta) {
            std::error_code ec;
            fs::remove_all(cacheDir, ec);
        }
    }

    fs::create_directories(cacheDir);
    if (!fs::exists(metaFile)) {
        std::ofstream ofs(metaFile, std::ios::binary);
        ofs.write(expectedMeta.data(), expectedMeta.size());
        ofs.close();
    }
    return cacheDir;
}

static std::vector<std::string> LoadCachedSlides(const std::wstring& cacheDir) {
    std::vector<std::string> results;
    if (!fs::exists(fs::path(cacheDir))) return results;
    for (int i = 1; i <= 500; ++i) {
        std::wstring wImg = cacheDir + L"\\Slide" + std::to_wstring(i) + L".PNG";
        if (fs::exists(fs::path(wImg))) {
            int ulen = WideCharToMultiByte(CP_UTF8, 0, wImg.c_str(), -1, NULL, 0, NULL, NULL);
            std::string uImg(ulen - 1, 0);
            WideCharToMultiByte(CP_UTF8, 0, wImg.c_str(), -1, &uImg[0], ulen, NULL, NULL);
            results.push_back(uImg);
        } else {
            break;
        }
    }
    return results;
}

static void ExtractMediaFromPptx(
    const std::wstring& wPptxPath,
    const std::wstring& cacheDir,
    int slideCount,
    std::vector<bool>& outHasVideo,
    std::vector<std::string>& outVideoPaths)
{
    outHasVideo.assign(slideCount, false);
    outVideoPaths.assign(slideCount, "");

    std::wstring ext = fs::path(wPptxPath).extension().wstring();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);
    if (ext != L".pptx") return;

    std::wstring unpackDir = cacheDir + L"\\pptx_unpacked";
    if (!fs::exists(unpackDir + L"\\ppt")) {
        std::wstring tempZip = cacheDir + L"\\temp_deck.zip";
        std::error_code ec;
        fs::copy_file(wPptxPath, tempZip, fs::copy_options::overwrite_existing, ec);
        if (!ec) {
            std::wstring cmd = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command \"Expand-Archive -Path '" + tempZip + L"' -DestinationPath '" + unpackDir + L"' -Force\"";
            STARTUPINFOW si = {}; si.cb = sizeof(si); si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
            PROCESS_INFORMATION pi = {};
            std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end()); cmdBuf.push_back(L'\0');
            if (CreateProcessW(NULL, cmdBuf.data(), NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
                WaitForSingleObject(pi.hProcess, 15000);
                CloseHandle(pi.hProcess);
                CloseHandle(pi.hThread);
            }
            fs::remove(tempZip, ec);
        }
    }

    QRegularExpression rxMedia(R"re(Target="\.\./media/([^"]+\.(mp4|mov|mkv|wmv|avi|m4v))")re", QRegularExpression::CaseInsensitiveOption);
    for (int s = 1; s <= slideCount; ++s) {
        QString relPath = QString::fromStdWString(unpackDir + L"\\ppt\\slides\\_rels\\slide" + std::to_wstring(s) + L".xml.rels");
        QFile f(relPath);
        if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) continue;
        QString content = QString::fromUtf8(f.readAll());
        f.close();

        QRegularExpressionMatch m = rxMedia.match(content);
        if (m.hasMatch()) {
            QString mediaFile = m.captured(1);
            QString fullMediaPath = QString::fromStdWString(unpackDir + L"\\ppt\\media\\") + mediaFile;
            if (QFileInfo::exists(fullMediaPath)) {
                outHasVideo[s - 1] = true;
                outVideoPaths[s - 1] = fullMediaPath.toStdString();
            }
        }
    }
}

static void StopAndResetVideoSource(ppt_source_data* data) {
    if (!data) return;
    data->is_video_playing.store(false);
    std::lock_guard<std::mutex> lock(data->video_mtx);
    obs_source_t* vs = data->video_source.load();
    if (vs) obs_source_media_stop(vs);
}

static void PlayVideoForSlide(ppt_source_data* data, const std::string& videoPath) {
    if (!data || videoPath.empty()) return;
    std::lock_guard<std::mutex> lock(data->video_mtx);

    obs_source_t* vs = data->video_source.load();
    if (!vs) {
        obs_data_t* settings = obs_data_create();
        obs_data_set_bool(settings, "is_local_file", true);
        obs_data_set_string(settings, "local_file", videoPath.c_str());
        obs_data_set_bool(settings, "looping", false);
        obs_data_set_bool(settings, "restart_on_activate", false);
        // Nonaktifkan hardware decode agar tidak berebut GPU dengan encoder Record
        obs_data_set_bool(settings, "hw_decode", false);

        vs = obs_source_create_private("ffmpeg_source", "ppt_embedded_video", settings);
        obs_data_release(settings);
        if (vs) {
            obs_source_add_audio_capture_callback(vs, PptVideoAudioCallback, data);
            obs_source_add_active_child(data->source, vs);
            obs_source_inc_showing(vs);
            obs_source_inc_active(vs);
            data->video_source.store(vs);
        }
        data->active_video_path = videoPath;
    } else if (data->active_video_path != videoPath) {
        obs_data_t* settings = obs_source_get_settings(vs);
        obs_data_set_string(settings, "local_file", videoPath.c_str());
        obs_data_set_bool(settings, "hw_decode", false);
        obs_source_update(vs, settings);
        obs_data_release(settings);
        data->active_video_path = videoPath;
    }

    if (vs) {
        obs_source_media_restart(vs);
        data->is_video_playing.store(true);
    }
}

static void SendCanvaKey(bool isNext) {
    obs_source_t* browserSrc = obs_get_source_by_name(CANVA_SOURCE_NAME);
    if (!browserSrc) return;

    obs_source_send_focus(browserSrc, true);

    struct obs_mouse_event me = {};
    me.x = isNext ? 1850 : 70;
    me.y = 540;
    obs_source_send_mouse_click(browserSrc, &me, MOUSE_LEFT, false, 1);
    obs_source_send_mouse_click(browserSrc, &me, MOUSE_LEFT, true, 1);

    QTimer::singleShot(40, [isNext]() {
        obs_source_t* src = obs_get_source_by_name(CANVA_SOURCE_NAME);
        if (!src) return;

        struct obs_key_event ke = {};
        ke.native_vkey = isNext ? VK_RIGHT : VK_LEFT;
        ke.native_scancode = MapVirtualKeyW(ke.native_vkey, MAPVK_VK_TO_VSC);
        ke.modifiers = 0;
        ke.text = (char*)"";

        obs_source_send_key_click(src, &ke, false);
        obs_source_send_key_click(src, &ke, true);

        obs_source_release(src);
    });

    obs_source_release(browserSrc);
}

void ppt_load_canva_url(const std::string& url) {
    if (!g_activeSource || url.empty()) return;
    StopAndResetVideoSource(g_activeSource);

    {
        std::lock_guard<std::mutex> lock(g_activeSource->browser_mtx);
        g_activeSource->canva_url = url;
        g_activeSource->is_canva_mode.store(true);
    }

    SetCanvaPublicSourceVisible(true, url);

    obs_data_t* srcSettings = obs_source_get_settings(g_activeSource->source);
    if (srcSettings) {
        obs_data_set_string(srcSettings, "canva_url", url.c_str());
        obs_data_release(srcSettings);
    }

    if (g_dock) g_dock->setCanvaModeUI(QString::fromStdString(url));
}

void ppt_exit_canva_mode() {
    if (!g_activeSource) return;
    {
        std::lock_guard<std::mutex> lock(g_activeSource->browser_mtx);
        g_activeSource->is_canva_mode.store(false);
    }
    SetCanvaPublicSourceVisible(false);

    if (g_dock) {
        std::lock_guard<std::mutex> plock(g_activeSource->paths_mtx);
        g_dock->updateDualPreview(g_activeSource->slide_paths, g_activeSource->current_index);
        g_dock->setSelectedIndex(g_activeSource->current_index);
        g_dock->refreshPlaylistUI(QString::fromStdString(g_activeSource->current_ppt_file));
    }
}

void ppt_video_control(int action) {
    if (!g_activeSource || g_activeSource->is_pdf_file || g_activeSource->is_canva_mode.load()) return;

    std::string targetVideo;
    {
        std::lock_guard<std::mutex> lock(g_activeSource->paths_mtx);
        int idx = g_activeSource->current_index;
        if (idx >= 0 && idx < (int)g_activeSource->slide_video_paths.size()) {
            targetVideo = g_activeSource->slide_video_paths[idx];
        }
    }
    if (targetVideo.empty()) return;

    if (action == 0) {
        bool needRestart = false;
        {
            std::lock_guard<std::mutex> lock(g_activeSource->video_mtx);
            obs_source_t* vs = g_activeSource->video_source.load();
            if (vs && g_activeSource->active_video_path == targetVideo && g_activeSource->is_video_playing.load()) {
                obs_source_media_play_pause(vs, false);
            } else {
                needRestart = true;
            }
        }
        if (needRestart) PlayVideoForSlide(g_activeSource, targetVideo);
    } else if (action == 1) {
        std::lock_guard<std::mutex> lock(g_activeSource->video_mtx);
        obs_source_t* vs = g_activeSource->video_source.load();
        if (vs) obs_source_media_play_pause(vs, true);
    } else if (action == 2) {
        StopAndResetVideoSource(g_activeSource);
    }
}

static QPixmap LoadScaledPixmapFast(const std::string& path, int targetW, int targetH) {
    QImageReader reader(QString::fromStdString(path));
    QSize origSize = reader.size();
    if (origSize.isValid()) {
        origSize.scale(targetW, targetH, Qt::KeepAspectRatio);
        reader.setScaledSize(origSize);
    }
    return QPixmap::fromImage(reader.read());
}

static HRESULT AutoWrap(int autoType, VARIANT* pvResult, IDispatch* pDisp, LPCOLESTR ptName, int cArgs...) {
    if (!pDisp) return E_INVALIDARG;
    va_list marker;
    va_start(marker, cArgs);
    DISPPARAMS dp = { NULL, NULL, 0, 0 };
    DISPID dispidNamed = DISPID_PROPERTYPUT;
    DISPID dispID;
    HRESULT hr = pDisp->GetIDsOfNames(IID_NULL, (LPOLESTR*)&ptName, 1, LOCALE_USER_DEFAULT, &dispID);
    if (FAILED(hr)) { va_end(marker); return hr; }
    VARIANT* pArgs = new VARIANT[cArgs + 1];
    for (int i = 0; i < cArgs; i++) pArgs[i] = va_arg(marker, VARIANT);
    dp.cArgs = cArgs;
    dp.rgvarg = pArgs;
    if (autoType & DISPATCH_PROPERTYPUT) {
        dp.cNamedArgs = 1;
        dp.rgdispidNamedArgs = &dispidNamed;
    }
    hr = pDisp->Invoke(dispID, IID_NULL, LOCALE_SYSTEM_DEFAULT, autoType, &dp, pvResult, NULL, NULL);
    delete[] pArgs;
    va_end(marker);
    return hr;
}

static void ppt_goto_slide(ppt_source_data* data, int index) {
    if (!data) return;
    {
        std::lock_guard<std::mutex> lock(data->browser_mtx);
        if (data->is_canva_mode.load()) {
            data->is_canva_mode.store(false);
            SetCanvaPublicSourceVisible(false);
        }
    }
    std::string targetPath;
    std::string videoPath;
    std::vector<std::string> pathsCopy;
    bool hasVideo = false;
    {
        std::lock_guard<std::mutex> lock(data->paths_mtx);
        if (data->slide_paths.empty()) return;
        index = std::clamp(index, 0, (int)data->slide_paths.size() - 1);
        data->current_index = index;
        targetPath = data->slide_paths[index];
        pathsCopy = data->slide_paths;
        if (index < (int)data->slide_has_video.size()) hasVideo = data->slide_has_video[index];
        if (index < (int)data->slide_video_paths.size()) videoPath = data->slide_video_paths[index];
    }

    StopAndResetVideoSource(data);
    if (hasVideo && !videoPath.empty() && data->auto_play_video) {
        PlayVideoForSlide(data, videoPath);
    }

    QImage img(QString::fromStdString(targetPath));
    if (!img.isNull()) {
        QImage bgraImg = img.convertToFormat(QImage::Format_ARGB32);
        uint32_t w = static_cast<uint32_t>(bgraImg.width());
        uint32_t h = static_cast<uint32_t>(bgraImg.height());
        const uint8_t* bits = bgraImg.constBits();

        obs_enter_graphics();
        if (data->static_texture) gs_texture_destroy(data->static_texture);
        data->static_texture = gs_texture_create(w, h, GS_BGRA, 1, &bits, 0);
        data->static_cx = w;
        data->static_cy = h;
        obs_leave_graphics();
    }

    if (g_dock && g_activeSource == data) {
        g_dock->setSelectedIndex(index);
        g_dock->updateDualPreview(pathsCopy, index);
        g_dock->setVideoBarVisible(hasVideo);
    }
}

static void RenderPdfProgressive(ppt_source_data* data, const std::wstring& wPdfPath, const std::wstring& outDir, int savedIndex, uint64_t gen) {
    std::wstring psScriptPath = outDir + L"\\render_pdf.ps1";
    std::string psContent =
        "param([string]$pdfPath, [string]$outDir)\r\n"
        "Add-Type -AssemblyName System.Runtime.WindowsRuntime\r\n"
        "$asTaskGeneric = ([System.WindowsRuntimeSystemExtensions].GetMethods() | Where-Object { $_.Name -eq 'AsTask' -and $_.GetParameters().Count -eq 1 -and $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncOperation`1' })[0]\r\n"
        "$asTaskAction = ([System.WindowsRuntimeSystemExtensions].GetMethods() | Where-Object { $_.Name -eq 'AsTask' -and $_.GetParameters().Count -eq 1 -and $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncAction' })[0]\r\n"
        "function Await($WinRtTask, $ResultType) { $t = $asTaskGeneric.MakeGenericMethod($ResultType).Invoke($null, @($WinRtTask)); $t.Wait(-1) | Out-Null; return $t.Result }\r\n"
        "function AwaitAction($WinRtTask) { $t = $asTaskAction.Invoke($null, @($WinRtTask)); $t.Wait(-1) | Out-Null }\r\n"
        "[Windows.Storage.StorageFile, Windows.Storage, ContentType=WindowsRuntime] | Out-Null\r\n"
        "[Windows.Data.Pdf.PdfDocument, Windows.Data.Pdf, ContentType=WindowsRuntime] | Out-Null\r\n"
        "[Windows.Storage.Streams.IRandomAccessStream, Windows.Storage.Streams, ContentType=WindowsRuntime] | Out-Null\r\n"
        "$file = Await ([Windows.Storage.StorageFile]::GetFileFromPathAsync($pdfPath)) ([Windows.Storage.StorageFile])\r\n"
        "$pdf = Await ([Windows.Data.Pdf.PdfDocument]::LoadFromFileAsync($file)) ([Windows.Data.Pdf.PdfDocument])\r\n"
        "$folder = Await ([Windows.Storage.StorageFolder]::GetFolderFromPathAsync($outDir)) ([Windows.Storage.StorageFolder])\r\n"
        "for ($i = 0; $i -lt $pdf.PageCount; $i++) {\r\n"
        "    $page = $pdf.GetPage($i)\r\n"
        "    $opts = New-Object Windows.Data.Pdf.PdfPageRenderOptions\r\n"
        "    $opts.DestinationWidth = 1600\r\n"
        "    if ($page.Size.Width -gt 0) { $opts.DestinationHeight = [uint32](1600 * ($page.Size.Height / $page.Size.Width)) }\r\n"
        "    $tmp = \"Slide$($i + 1).tmp\"; $fin = \"Slide$($i + 1).PNG\"\r\n"
        "    $outFile = Await ($folder.CreateFileAsync($tmp, [Windows.Storage.CreationCollisionOption]::ReplaceExisting)) ([Windows.Storage.StorageFile])\r\n"
        "    $stream = Await ($outFile.OpenAsync([Windows.Storage.FileAccessMode]::ReadWrite)) ([Windows.Storage.Streams.IRandomAccessStream])\r\n"
        "    AwaitAction ($page.RenderToStreamAsync($stream, $opts))\r\n"
        "    $stream.Dispose(); $page.Dispose()\r\n"
        "    Move-Item -Path \"$outDir\\$tmp\" -Destination \"$outDir\\$fin\" -Force\r\n"
        "}\r\n"
        "Set-Content -Path \"$outDir\\done.txt\" -Value '1'\r\n";

    std::ofstream ofs(fs::path(psScriptPath), std::ios::binary);
    ofs.write(psContent.data(), psContent.size());
    ofs.close();

    std::wstring cmdLine = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" + psScriptPath + L"\" -pdfPath \"" + wPdfPath + L"\" -outDir \"" + outDir + L"\"";
    STARTUPINFOW si = {}; si.cb = sizeof(si); si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi = {};
    std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end()); cmdBuf.push_back(L'\0');

    if (!CreateProcessW(NULL, cmdBuf.data(), NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) return;

    {
        std::lock_guard<std::mutex> lock(data->paths_mtx);
        data->slide_paths.clear();
        data->slide_has_video.clear();
        data->slide_video_paths.clear();
    }
    if (g_dock) QMetaObject::invokeMethod(g_dock, []() { g_dock->clearThumbnails(); g_dock->setVideoBarVisible(false); }, Qt::QueuedConnection);

    int nextPage = 1;
    bool firstDisplayed = false;
    fs::path doneFile = fs::path(outDir) / L"done.txt";

    while (g_loadGeneration.load() == gen) {
        std::wstring wImg = outDir + L"\\Slide" + std::to_wstring(nextPage) + L".PNG";
        if (fs::exists(fs::path(wImg))) {
            int ulen = WideCharToMultiByte(CP_UTF8, 0, wImg.c_str(), -1, NULL, 0, NULL, NULL);
            std::string uImg(ulen - 1, 0);
            WideCharToMultiByte(CP_UTF8, 0, wImg.c_str(), -1, &uImg[0], ulen, NULL, NULL);
            int idx = nextPage - 1;
            {
                std::lock_guard<std::mutex> lock(data->paths_mtx);
                data->slide_paths.push_back(uImg);
                data->slide_has_video.push_back(false);
                data->slide_video_paths.push_back("");
            }
            if (g_dock) QMetaObject::invokeMethod(g_dock, [uImg, idx]() { if (g_dock) g_dock->appendThumbnail(uImg, idx); }, Qt::QueuedConnection);
            if (!firstDisplayed && (idx == savedIndex || (savedIndex == 0 && idx == 0))) {
                firstDisplayed = true;
                QMetaObject::invokeMethod(qApp, [data, idx]() { ppt_goto_slide(data, idx); }, Qt::QueuedConnection);
            }
            nextPage++;
        } else {
            if (fs::exists(doneFile)) break;
            if (WaitForSingleObject(pi.hProcess, 40) == WAIT_OBJECT_0 && !fs::exists(fs::path(wImg))) break;
        }
    }
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
}

static std::vector<std::string> ExportPowerPointSlidesCom(const std::wstring& wFilePath, const std::wstring& outDir, std::string& outError) {
    std::vector<std::string> results;
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

    IDispatch* pApp = nullptr;
    CLSID clsid;
    if (FAILED(CLSIDFromProgID(L"PowerPoint.Application", &clsid)) ||
        FAILED(CoCreateInstance(clsid, NULL, CLSCTX_LOCAL_SERVER, IID_IDispatch, (void**)&pApp)) || !pApp) {
        outError = "Gagal menjalankan PowerPoint Desktop.";
        return results;
    }

    VARIANT argVis; VariantInit(&argVis); argVis.vt = VT_I4; argVis.lVal = -1;
    AutoWrap(DISPATCH_PROPERTYPUT, NULL, pApp, L"Visible", 1, argVis);
    VARIANT argWin; VariantInit(&argWin); argWin.vt = VT_I4; argWin.lVal = 2;
    AutoWrap(DISPATCH_PROPERTYPUT, NULL, pApp, L"WindowState", 1, argWin);

    VARIANT vPresSet; VariantInit(&vPresSet);
    if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vPresSet, pApp, L"Presentations", 0)) && vPresSet.pdispVal) {
        IDispatch* pPresSet = vPresSet.pdispVal;
        VARIANT aW, aU, aR, aF, vPres;
        VariantInit(&aW); aW.vt = VT_I4; aW.lVal = -1;
        VariantInit(&aU); aU.vt = VT_I4; aU.lVal = 0;
        VariantInit(&aR); aR.vt = VT_I4; aR.lVal = -1;
        VariantInit(&aF); aF.vt = VT_BSTR; aF.bstrVal = SysAllocString(wFilePath.c_str());
        VariantInit(&vPres);

        if (SUCCEEDED(AutoWrap(DISPATCH_METHOD, &vPres, pPresSet, L"Open", 4, aW, aU, aR, aF)) && vPres.pdispVal) {
            IDispatch* pPres = vPres.pdispVal;
            if (!fs::exists(fs::path(outDir + L"\\Slide1.PNG"))) {
                VARIANT aH, aWd, aFl, aP;
                VariantInit(&aH); aH.vt = VT_I4; aH.lVal = 1080;
                VariantInit(&aWd); aWd.vt = VT_I4; aWd.lVal = 1920;
                VariantInit(&aFl); aFl.vt = VT_BSTR; aFl.bstrVal = SysAllocString(L"PNG");
                VariantInit(&aP); aP.vt = VT_BSTR; aP.bstrVal = SysAllocString(outDir.c_str());
                AutoWrap(DISPATCH_METHOD, NULL, pPres, L"Export", 4, aH, aWd, aFl, aP);
                SysFreeString(aFl.bstrVal); SysFreeString(aP.bstrVal);
            }
            AutoWrap(DISPATCH_METHOD, NULL, pPres, L"Close", 0);
            pPres->Release();
            results = LoadCachedSlides(outDir);
        } else {
            outError = "PowerPoint gagal membuka file.";
        }
        SysFreeString(aF.bstrVal);
        pPresSet->Release();
    }

    AutoWrap(DISPATCH_METHOD, NULL, pApp, L"Quit", 0);
    pApp->Release();
    return results;
}

void ppt_next_slide() {
    if (!g_activeSource) return;
    if (g_activeSource->is_canva_mode.load()) {
        SendCanvaKey(true);
        return;
    }
    size_t count = 0; int curIdx = 0;
    { std::lock_guard<std::mutex> lock(g_activeSource->paths_mtx); count = g_activeSource->slide_paths.size(); curIdx = g_activeSource->current_index; }
    if (count > 0 && curIdx + 1 < (int)count) ppt_goto_slide(g_activeSource, curIdx + 1);
}

void ppt_prev_slide() {
    if (!g_activeSource) return;
    if (g_activeSource->is_canva_mode.load()) {
        SendCanvaKey(false);
        return;
    }
    size_t count = 0; int curIdx = 0;
    { std::lock_guard<std::mutex> lock(g_activeSource->paths_mtx); count = g_activeSource->slide_paths.size(); curIdx = g_activeSource->current_index; }
    if (count > 0 && curIdx - 1 >= 0) ppt_goto_slide(g_activeSource, curIdx - 1);
}

static void PerformPptLoad(ppt_source_data* data, bool preserveSlideIndex) {
    if (!data || data->current_ppt_file.empty()) return;
    int savedIndex = preserveSlideIndex ? data->current_index : 0;
    uint64_t gen = ++g_loadGeneration;

    StopAndResetVideoSource(data);

    if (g_dock) {
        QString qFilePath = QString::fromStdString(data->current_ppt_file);
        QMetaObject::invokeMethod(g_dock, [qFilePath]() { if (g_dock) g_dock->addFileToPlaylist(qFilePath, true); }, Qt::QueuedConnection);
    }

    std::string winPathStr = data->current_ppt_file;
    std::replace(winPathStr.begin(), winPathStr.end(), '/', '\\');
    int wlen = MultiByteToWideChar(CP_UTF8, 0, winPathStr.c_str(), -1, NULL, 0);
    std::wstring wFilePath(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, winPathStr.c_str(), -1, &wFilePath[0], wlen);

    fs::path fsFile(wFilePath);
    if (!fs::exists(fsFile)) {
        if (g_dock) QMetaObject::invokeMethod(g_dock, []() { g_dock->setStatusText("Error: File tidak ditemukan."); }, Qt::QueuedConnection);
        return;
    }

    std::wstring ext = fsFile.extension().wstring();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);
    data->is_pdf_file = (ext == L".pdf");
    data->last_write_time = GetFileLastWriteTime(data->current_ppt_file);
    std::wstring outDir = GetCacheDirForFile(data->current_ppt_file, data->last_write_time);

    if (data->is_pdf_file) {
        auto cachedPaths = LoadCachedSlides(outDir);
        if (!cachedPaths.empty()) {
            std::vector<bool> emptyVid(cachedPaths.size(), false);
            std::vector<std::string> emptyPaths(cachedPaths.size(), "");
            {
                std::lock_guard<std::mutex> lock(data->paths_mtx);
                data->slide_paths = cachedPaths; data->slide_has_video = emptyVid; data->slide_video_paths = emptyPaths;
            }
            if (savedIndex >= (int)cachedPaths.size()) savedIndex = 0;
            ppt_goto_slide(data, savedIndex);
            if (g_dock) QMetaObject::invokeMethod(g_dock, [cachedPaths, emptyVid, savedIndex]() {
                g_dock->loadThumbnails(cachedPaths, emptyVid); g_dock->setSelectedIndex(savedIndex); g_dock->updateDualPreview(cachedPaths, savedIndex); g_dock->setVideoBarVisible(false);
            }, Qt::QueuedConnection);
            return;
        }
        std::thread([data, wFilePath, outDir, savedIndex, gen]() { RenderPdfProgressive(data, wFilePath, outDir, savedIndex, gen); }).detach();
        return;
    }

    if (g_dock) QMetaObject::invokeMethod(g_dock, []() { g_dock->setStatusText("Memuat slide & mengekstrak video tertanam..."); }, Qt::QueuedConnection);
    std::vector<std::string> paths = LoadCachedSlides(outDir);
    std::string errMsg;
    if (paths.empty()) paths = ExportPowerPointSlidesCom(wFilePath, outDir, errMsg);

    if (!paths.empty()) {
        std::vector<bool> hasVideo;
        std::vector<std::string> videoPaths;
        ExtractMediaFromPptx(wFilePath, outDir, (int)paths.size(), hasVideo, videoPaths);
        {
            std::lock_guard<std::mutex> lock(data->paths_mtx);
            data->slide_paths = paths; data->slide_has_video = hasVideo; data->slide_video_paths = videoPaths;
        }
        if (savedIndex >= (int)paths.size()) savedIndex = 0;
        ppt_goto_slide(data, savedIndex);
        if (g_dock) QMetaObject::invokeMethod(g_dock, [paths, hasVideo, savedIndex]() {
            g_dock->loadThumbnails(paths, hasVideo); g_dock->setSelectedIndex(savedIndex); g_dock->updateDualPreview(paths, savedIndex);
            g_dock->setVideoBarVisible((savedIndex < (int)hasVideo.size()) ? hasVideo[savedIndex] : false);
        }, Qt::QueuedConnection);
    } else if (g_dock) {
        QString qErr = QString::fromStdString(errMsg);
        QMetaObject::invokeMethod(g_dock, [qErr]() { g_dock->setStatusText("Error: " + qErr); }, Qt::QueuedConnection);
    }
}

void ppt_reload_current() {
    if (!g_activeSource) return;
    if (g_activeSource->is_canva_mode.load() && !g_activeSource->canva_url.empty()) {
        ppt_load_canva_url(g_activeSource->canva_url);
    } else {
        PerformPptLoad(g_activeSource, true);
    }
}

void ppt_switch_file(const std::string& utf8Path) {
    if (!g_activeSource || utf8Path.empty()) return;
    {
        std::lock_guard<std::mutex> lock(g_activeSource->browser_mtx);
        g_activeSource->is_canva_mode.store(false);
    }
    SetCanvaPublicSourceVisible(false);

    obs_data_t* settings = obs_source_get_settings(g_activeSource->source);
    if (settings) {
        obs_data_set_string(settings, "ppt_file", utf8Path.c_str());
        obs_source_update(g_activeSource->source, settings);
        obs_data_release(settings);
    } else {
        g_activeSource->current_ppt_file = utf8Path;
        PerformPptLoad(g_activeSource, false);
    }
    if (g_dock && g_dock->tabWidget) g_dock->tabWidget->setCurrentIndex(0);
}

void ppt_clear_active_source() {
    g_loadGeneration++;
    SetCanvaPublicSourceVisible(false);
    std::lock_guard<std::mutex> slock(g_sourcesMtx);
    for (auto* data : g_allSources) {
        StopAndResetVideoSource(data);
        { std::lock_guard<std::mutex> block(data->browser_mtx); data->is_canva_mode.store(false); }
        { std::lock_guard<std::mutex> plock(data->paths_mtx); data->slide_paths.clear(); data->slide_has_video.clear(); data->slide_video_paths.clear(); data->current_index = 0; }
        data->current_ppt_file.clear(); data->last_write_time = 0;
        obs_enter_graphics();
        if (data->static_texture) { gs_texture_destroy(data->static_texture); data->static_texture = nullptr; }
        obs_leave_graphics();
    }
    if (g_dock) {
        g_dock->clearThumbnails(); g_dock->setVideoBarVisible(false);
        g_dock->activePreviewLabel->clear(); g_dock->activePreviewLabel->setText("No Slide");
        g_dock->nextPreviewLabel->clear(); g_dock->nextPreviewLabel->setText("End of Deck");
        g_dock->setStatusText("Belum ada file PPT / PDF dimuat.");
    }
}

static QString GetPlaylistStoragePath() {
    QString configDir = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    QDir().mkpath(configDir);
    return configDir + "/obs-vmix-ppt-playlist.json";
}

PptControllerWidget::PptControllerWidget(QWidget* parent) : QWidget(parent) {
    this->setStyleSheet(
        "QWidget { background-color: #1e2024; color: #e2e8f0; font-family: 'Segoe UI', sans-serif; font-size: 12px; }"
        "QLabel#statusBar { background-color: #272a30; border: 1px solid #3a3f47; border-radius: 4px; padding: 6px 8px; color: #cbd5e1; }"
        "QLineEdit { background-color: #111317; border: 1px solid #3a3f47; border-radius: 4px; padding: 5px 8px; color: #f8fafc; }"
        "QLineEdit:focus { border: 1px solid #3b82f6; }"
        "QTabWidget::pane { border: 1px solid #3a3f47; background-color: #1e2024; border-radius: 4px; top: -1px; }"
        "QTabBar::tab { background-color: #272a30; color: #94a3b8; border: 1px solid #3a3f47; padding: 7px 14px; margin-right: 2px; border-top-left-radius: 5px; border-top-right-radius: 5px; font-weight: bold; }"
        "QTabBar::tab:selected { background-color: #1e2024; color: #ffffff; border-bottom-color: #1e2024; }"
        "QTabBar::tab:hover:!selected { background-color: #32363e; color: #e2e8f0; }"
        "QListWidget { background-color: #23262b; border: none; outline: none; padding: 4px; }"
        "QListWidget::item { background-color: #2b2f36; border: 2px solid #3a3f47; border-radius: 6px; padding: 4px; margin: 2px; color: #f8fafc; font-weight: bold; }"
        "QListWidget::item:selected { border: 2px solid #3b82f6; background-color: #1e3a8a; color: #ffffff; }"
        "QPushButton { background-color: #363a42; border: 1px solid #4b5563; border-radius: 5px; padding: 7px 10px; font-weight: bold; color: #f1f5f9; }"
        "QPushButton:hover { background-color: #464b55; }"
        "QCheckBox { spacing: 5px; font-weight: bold; color: #cbd5e1; }"
    );

    QVBoxLayout* mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(8, 8, 8, 8);
    mainLayout->setSpacing(8);

    QHBoxLayout* dualPreviewLayout = new QHBoxLayout();
    dualPreviewLayout->setSpacing(10);

    QVBoxLayout* activeCol = new QVBoxLayout();
    activeCol->setSpacing(4);
    QLabel* activeTitle = new QLabel("ACTIVE (LIVE)");
    activeTitle->setAlignment(Qt::AlignCenter);
    activeTitle->setStyleSheet("font-weight: bold; color: #ef4444; font-size: 11px;");
    activePreviewLabel = new QLabel("No Slide");
    activePreviewLabel->setFixedSize(192, 108);
    activePreviewLabel->setAlignment(Qt::AlignCenter);
    activePreviewLabel->setStyleSheet("background-color: #111317; border: 2px solid #ef4444; border-radius: 4px; color: #94a3b8;");
    activeCol->addWidget(activeTitle);
    activeCol->addWidget(activePreviewLabel, 0, Qt::AlignCenter);

    QVBoxLayout* nextCol = new QVBoxLayout();
    nextCol->setSpacing(4);
    QLabel* nextTitle = new QLabel("NEXT SLIDE (PREVIEW)");
    nextTitle->setAlignment(Qt::AlignCenter);
    nextTitle->setStyleSheet("font-weight: bold; color: #22c55e; font-size: 11px;");
    nextPreviewLabel = new QLabel("End of Deck");
    nextPreviewLabel->setFixedSize(192, 108);
    nextPreviewLabel->setAlignment(Qt::AlignCenter);
    nextPreviewLabel->setStyleSheet("background-color: #111317; border: 2px solid #22c55e; border-radius: 4px; color: #94a3b8;");
    nextCol->addWidget(nextTitle);
    nextCol->addWidget(nextPreviewLabel, 0, Qt::AlignCenter);

    dualPreviewLayout->addLayout(activeCol);
    dualPreviewLayout->addLayout(nextCol);

    statusLabel = new QLabel("Belum ada file PPT / PDF dimuat.");
    statusLabel->setObjectName("statusBar");

    videoControlBar = new QWidget();
    videoControlBar->setStyleSheet("background-color: #1e293b; border: 1px solid #3b82f6; border-radius: 5px;");
    QHBoxLayout* videoBarLayout = new QHBoxLayout(videoControlBar);
    videoBarLayout->setContentsMargins(8, 5, 8, 5);
    videoBarLayout->setSpacing(6);

    QLabel* vidLabel = new QLabel("VIDEO:");
    vidLabel->setStyleSheet("border: none; color: #60a5fa; font-weight: bold; font-size: 11px;");
    btnVideoPlay = new QPushButton("Play");
    btnVideoPause = new QPushButton("Pause");
    btnVideoStop = new QPushButton("Stop");
    chkAutoPlayVideo = new QCheckBox("Auto-Play");
    chkAutoPlayVideo->setChecked(true);
    chkAutoPlayVideo->setStyleSheet("border: none;");

    btnVideoPlay->setStyleSheet("background-color: #14532d; border: 1px solid #22c55e; color: #4ade80; padding: 4px 10px;");
    btnVideoPause->setStyleSheet("background-color: #422006; border: 1px solid #eab308; color: #fde047; padding: 4px 10px;");
    btnVideoStop->setStyleSheet("background-color: #450a0a; border: 1px solid #ef4444; color: #f87171; padding: 4px 10px;");

    videoBarLayout->addWidget(vidLabel);
    videoBarLayout->addWidget(btnVideoPlay);
    videoBarLayout->addWidget(btnVideoPause);
    videoBarLayout->addWidget(btnVideoStop);
    videoBarLayout->addStretch();
    videoBarLayout->addWidget(chkAutoPlayVideo);
    videoControlBar->setVisible(false);

    tabWidget = new QTabWidget();

    QWidget* slidesTab = new QWidget();
    QVBoxLayout* slidesTabLayout = new QVBoxLayout(slidesTab);
    slidesTabLayout->setContentsMargins(4, 4, 4, 4);
    thumbnailList = new QListWidget();
    thumbnailList->setViewMode(QListView::IconMode);
    thumbnailList->setIconSize(QSize(160, 90));
    thumbnailList->setResizeMode(QListView::Adjust);
    thumbnailList->setSpacing(6);
    slidesTabLayout->addWidget(thumbnailList);

    QWidget* playlistTab = new QWidget();
    QVBoxLayout* playlistTabLayout = new QVBoxLayout(playlistTab);
    playlistTabLayout->setContentsMargins(6, 6, 6, 6);
    playlistTabLayout->setSpacing(6);

    QLabel* canvaLabel = new QLabel("Link URL Presentasi Canva (Disimpan ke Playlist dulu):");
    canvaLabel->setStyleSheet("color: #38bdf8; font-weight: bold; font-size: 11px;");
    QHBoxLayout* canvaRow = new QHBoxLayout();
    canvaUrlInput = new QLineEdit();
    canvaUrlInput->setPlaceholderText("https://www.canva.com/design/.../view?embed");
    QPushButton* btnLoadCanva = new QPushButton("+ Tambah Canva");
    QPushButton* btnExitCanva = new QPushButton("Exit Canva");
    btnLoadCanva->setStyleSheet("background-color: #0c4a6e; border: 1px solid #38bdf8; color: #e0f2fe;");
    canvaRow->addWidget(canvaUrlInput);
    canvaRow->addWidget(btnLoadCanva);
    canvaRow->addWidget(btnExitCanva);

    QLabel* playlistHint = new QLabel("Klik 2x item [PPTX/PDF] atau [CANVA] di bawah untuk mengaktifkan di OBS:");
    playlistHint->setStyleSheet("color: #94a3b8; font-size: 11px;");
    playlistWidget = new QListWidget();

    QHBoxLayout* playlistBtnRow = new QHBoxLayout();
    playlistBtnRow->setSpacing(6);
    QPushButton* btnAddFiles = new QPushButton("+ Tambah File");
    QPushButton* btnDeleteFile = new QPushButton("Delete");
    QPushButton* btnClearList = new QPushButton("Clear List");
    QPushButton* btnClearCache = new QPushButton("Clear Cache");
    btnAddFiles->setStyleSheet("background-color: #14532d; border: 1px solid #22c55e; color: #4ade80;");
    btnClearList->setStyleSheet("background-color: #450a0a; border: 1px solid #ef4444; color: #f87171;");
    btnClearCache->setStyleSheet("background-color: #431407; border: 1px solid #f97316; color: #fdba74;");
    playlistBtnRow->addWidget(btnAddFiles);
    playlistBtnRow->addWidget(btnDeleteFile);
    playlistBtnRow->addWidget(btnClearList);
    playlistBtnRow->addWidget(btnClearCache);

    playlistTabLayout->addWidget(canvaLabel);
    playlistTabLayout->addLayout(canvaRow);
    playlistTabLayout->addWidget(playlistHint);
    playlistTabLayout->addWidget(playlistWidget);
    playlistTabLayout->addLayout(playlistBtnRow);

    tabWidget->addTab(slidesTab, "Slides Grid");
    tabWidget->addTab(playlistTab, "Playlist / Decks (0)");

    qApp->installEventFilter(this);
    thumbnailList->installEventFilter(this);

    QHBoxLayout* btnLayout = new QHBoxLayout();
    btnLayout->setSpacing(6);
    QPushButton* btnPrev = new QPushButton("Prev");
    QPushButton* btnNext = new QPushButton("Next");
    btnReload = new QPushButton("Reload");
    btnBlackout = new QPushButton("Blackout");
    btnBlackout->setCheckable(true);
    btnPointer = new QPushButton("Pointer: ON");
    btnPointer->setCheckable(true);
    btnPointer->setChecked(true);
    btnPointer->setStyleSheet("background-color: #14532d; border: 1px solid #22c55e; color: #4ade80;");
    btnLayout->addWidget(btnPrev);
    btnLayout->addWidget(btnNext);
    btnLayout->addWidget(btnReload);
    btnLayout->addWidget(btnBlackout);
    btnLayout->addWidget(btnPointer);

    mainLayout->addLayout(dualPreviewLayout);
    mainLayout->addWidget(statusLabel);
    mainLayout->addWidget(videoControlBar);
    mainLayout->addWidget(tabWidget);
    mainLayout->addLayout(btnLayout);

    loadPlaylistFromDisk();

    connect(thumbnailList, &QListWidget::currentRowChanged, [](int row) {
        if (g_activeSource && row >= 0) ppt_goto_slide(g_activeSource, row);
    });
    connect(btnNext, &QPushButton::clicked, []() { ppt_next_slide(); });
    connect(btnPrev, &QPushButton::clicked, []() { ppt_prev_slide(); });
    connect(btnReload, &QPushButton::clicked, []() { ppt_reload_current(); });
    connect(btnBlackout, &QPushButton::toggled, [this](bool checked) {
        if (g_activeSource) g_activeSource->is_blackout.store(checked);
        btnBlackout->setStyleSheet(checked ? "background-color: #7f1d1d; border: 1px solid #ef4444; color: #ffffff;" : "");
    });
    connect(btnPointer, &QPushButton::toggled, [this](bool checked) {
        g_pointerEnabled = checked;
        btnPointer->setText(checked ? "Pointer: ON" : "Pointer: OFF");
        btnPointer->setStyleSheet(checked
            ? "background-color: #14532d; border: 1px solid #22c55e; color: #4ade80;"
            : "background-color: #363a42; border: 1px solid #4b5563; color: #94a3b8;");
    });

    connect(btnLoadCanva, &QPushButton::clicked, [this]() {
        QString url = canvaUrlInput->text().trimmed();
        if (url.isEmpty()) return;
        if (url.contains("canva.com/design/", Qt::CaseInsensitive) &&
            url.contains("/view", Qt::CaseInsensitive) &&
            !url.contains("?embed", Qt::CaseInsensitive)) {
            url += "?embed";
        }
        addFileToPlaylist(url, true);
        canvaUrlInput->clear();
        setStatusText("Link Canva ditambahkan ke Playlist (belum aktif). Klik 2x di Playlist untuk menampilkan.");
    });
    connect(btnExitCanva, &QPushButton::clicked, []() { ppt_exit_canva_mode(); });

    connect(btnVideoPlay, &QPushButton::clicked, []() { ppt_video_control(0); });
    connect(btnVideoPause, &QPushButton::clicked, []() { ppt_video_control(1); });
    connect(btnVideoStop, &QPushButton::clicked, []() { ppt_video_control(2); });
    connect(chkAutoPlayVideo, &QCheckBox::toggled, [](bool checked) {
        if (g_activeSource) {
            g_activeSource->auto_play_video = checked;
            obs_data_t* settings = obs_source_get_settings(g_activeSource->source);
            if (settings) { obs_data_set_bool(settings, "auto_play_video", checked); obs_data_release(settings); }
        }
    });

    connect(btnAddFiles, &QPushButton::clicked, [this]() {
        QStringList files = QFileDialog::getOpenFileNames(this, "Pilih File Presentasi", QString(), "Presentation Files (*.pptx *.ppt *.pdf)");
        if (!files.isEmpty()) {
            for (const QString& f : files) addFileToPlaylist(f, false);
            savePlaylistToDisk();
            if (g_activeSource && g_activeSource->current_ppt_file.empty()) ppt_switch_file(files.first().toStdString());
        }
    });
    connect(btnDeleteFile, &QPushButton::clicked, [this]() { removeSelectedPlaylistItem(); });
    connect(btnClearList, &QPushButton::clicked, [this]() { clearPlaylist(); });
    connect(btnClearCache, &QPushButton::clicked, [this]() { clearAllCache(); });

    connect(playlistWidget, &QListWidget::itemDoubleClicked, [this](QListWidgetItem* item) {
        if (!item) return;
        QString path = item->data(Qt::UserRole).toString();
        if (path.isEmpty()) return;

        if (path.startsWith("http://", Qt::CaseInsensitive) || path.startsWith("https://", Qt::CaseInsensitive)) {
            ppt_load_canva_url(path.toStdString());
            refreshPlaylistUI(path);
        } else {
            ppt_switch_file(path.toStdString());
        }
    });
}

void PptControllerWidget::setCanvaModeUI(const QString& url) {
    setVideoBarVisible(false);
    activePreviewLabel->clear();
    activePreviewLabel->setText("CANVA LIVE\n(Canva Live (Auto))");
    nextPreviewLabel->clear();
    nextPreviewLabel->setText("Use Prev / Next\nor Pointer");
    statusLabel->setText("MODE CANVA AKTIF | " + url.left(50) + "...");
}

void PptControllerWidget::setVideoBarVisible(bool visible) { if (videoControlBar) videoControlBar->setVisible(visible); }
void PptControllerWidget::setAutoPlayChecked(bool checked) {
    if (chkAutoPlayVideo) {
        chkAutoPlayVideo->blockSignals(true);
        chkAutoPlayVideo->setChecked(checked);
        chkAutoPlayVideo->blockSignals(false);
    }
}

void PptControllerWidget::addFileToPlaylist(const QString& filePath, bool autoSave) {
    QString raw = filePath.trimmed();
    if (raw.isEmpty()) return;
    bool isUrl = raw.startsWith("http://", Qt::CaseInsensitive) || raw.startsWith("https://", Qt::CaseInsensitive);
    QString normPath = isUrl ? raw : QDir::fromNativeSeparators(raw);

    bool exists = false;
    for (const QString& existing : savedPlaylist) {
        if (existing.compare(normPath, Qt::CaseInsensitive) == 0) { exists = true; break; }
    }
    if (!exists) {
        savedPlaylist.append(normPath);
        if (autoSave) savePlaylistToDisk();
    }
    refreshPlaylistUI(normPath);
}

void PptControllerWidget::removeSelectedPlaylistItem() {
    int row = playlistWidget->currentRow();
    if (row < 0 || row >= savedPlaylist.size()) return;
    savedPlaylist.removeAt(row);
    savePlaylistToDisk();
    refreshPlaylistUI(g_activeSource ? QString::fromStdString(g_activeSource->current_ppt_file) : QString());
}

void PptControllerWidget::clearPlaylist() { savedPlaylist.clear(); savePlaylistToDisk(); ppt_clear_active_source(); refreshPlaylistUI(); }

void PptControllerWidget::clearAllCache() {
    ppt_clear_active_source();
    wchar_t tempPath[MAX_PATH];
    GetTempPathW(MAX_PATH, tempPath);
    fs::path rootCacheDir = fs::path(tempPath) / L"obs_vmix_ppt_cache";
    std::error_code ec;
    if (fs::exists(rootCacheDir, ec)) fs::remove_all(rootCacheDir, ec);
    setStatusText(!ec ? "Semua cache slide & video berhasil dibersihkan." : "Sebagian cache sedang dipakai.");
}

void PptControllerWidget::refreshPlaylistUI(const QString& activePath) {
    playlistWidget->clear();
    QString normActive = QDir::fromNativeSeparators(activePath);
    for (int i = 0; i < savedPlaylist.size(); ++i) {
        const QString& p = savedPlaylist[i];
        bool isUrl = p.startsWith("http://", Qt::CaseInsensitive) || p.startsWith("https://", Qt::CaseInsensitive);
        bool isCurrent = (!normActive.isEmpty() && p.compare(normActive, Qt::CaseInsensitive) == 0) ||
                         (!activePath.isEmpty() && p.compare(activePath, Qt::CaseInsensitive) == 0);

        QString label;
        if (isUrl) {
            label = QString("%1. [CANVA] %2%3").arg(i + 1).arg(p.left(45) + (p.length() > 45 ? "..." : "")).arg(isCurrent ? "   (AKTIF)" : "");
        } else {
            QFileInfo fi(p);
            label = QString("%1. [%2] %3%4").arg(i + 1).arg(fi.suffix().toUpper()).arg(fi.fileName()).arg(isCurrent ? "   (AKTIF)" : "");
        }

        QListWidgetItem* item = new QListWidgetItem(label);
        item->setData(Qt::UserRole, p);
        item->setToolTip(p);
        if (isCurrent) item->setForeground(isUrl ? QColor("#38bdf8") : QColor("#4ade80"));
        playlistWidget->addItem(item);
    }
    tabWidget->setTabText(1, QString("Playlist / Decks (%1)").arg(savedPlaylist.size()));
}

void PptControllerWidget::savePlaylistToDisk() {
    QJsonArray arr; for (const QString& p : savedPlaylist) arr.append(p);
    QJsonObject root; root["playlist"] = arr;
    QFile file(GetPlaylistStoragePath());
    if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) { file.write(QJsonDocument(root).toJson(QJsonDocument::Indented)); file.close(); }
}

void PptControllerWidget::loadPlaylistFromDisk() {
    QFile file(GetPlaylistStoragePath());
    if (!file.open(QIODevice::ReadOnly)) { refreshPlaylistUI(); return; }
    QJsonDocument doc = QJsonDocument::fromJson(file.readAll()); file.close();
    if (doc.isObject()) {
        savedPlaylist.clear();
        for (const QJsonValue& val : doc.object().value("playlist").toArray()) {
            QString p = val.toString().trimmed();
            bool isUrl = p.startsWith("http://", Qt::CaseInsensitive) || p.startsWith("https://", Qt::CaseInsensitive);
            if (!p.isEmpty() && (isUrl || QFileInfo::exists(p))) {
                savedPlaylist.append(p);
            }
        }
    }
    refreshPlaylistUI();
}

bool PptControllerWidget::eventFilter(QObject* watched, QEvent* event) {
    if (g_pointerEnabled && g_activeSource && (event->type() == QEvent::KeyPress || event->type() == QEvent::ShortcutOverride)) {
        QKeyEvent* keyEvent = static_cast<QKeyEvent*>(event);
        int k = keyEvent->key();
        if (k == Qt::Key_Right || k == Qt::Key_PageDown || (watched == thumbnailList && k == Qt::Key_Down)) {
            if (event->type() == QEvent::KeyPress) TriggerDebounceNav(true); event->accept(); return true;
        } else if (k == Qt::Key_Left || k == Qt::Key_PageUp || (watched == thumbnailList && k == Qt::Key_Up)) {
            if (event->type() == QEvent::KeyPress) TriggerDebounceNav(false); event->accept(); return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void PptControllerWidget::setStatusText(const QString& text) { statusLabel->setText(text); }
void PptControllerWidget::clearThumbnails() { thumbnailList->clear(); }
void PptControllerWidget::appendThumbnail(const std::string& imagePath, int index) {
    thumbnailList->addItem(new QListWidgetItem(QIcon(LoadScaledPixmapFast(imagePath, 160, 90)), QString("Slide %1").arg(index + 1)));
    statusLabel->setText(QString("Memuat halaman... (%1 slide siap)").arg(thumbnailList->count()));
}

void PptControllerWidget::updateDualPreview(const std::vector<std::string>& imagePaths, int currentIndex) {
    if (currentIndex >= 0 && currentIndex < (int)imagePaths.size()) {
        activePreviewLabel->setPixmap(LoadScaledPixmapFast(imagePaths[currentIndex], 192, 108));
    }
    if (currentIndex + 1 >= 0 && currentIndex + 1 < (int)imagePaths.size()) {
        nextPreviewLabel->setPixmap(LoadScaledPixmapFast(imagePaths[currentIndex + 1], 192, 108));
    } else {
        nextPreviewLabel->clear(); nextPreviewLabel->setText("End of Presentation");
    }
}

void PptControllerWidget::loadThumbnails(const std::vector<std::string>& imagePaths, const std::vector<bool>& hasVideo) {
    thumbnailList->clear();
    for (size_t i = 0; i < imagePaths.size(); ++i) {
        bool vid = (i < hasVideo.size()) ? hasVideo[i] : false;
        thumbnailList->addItem(new QListWidgetItem(QIcon(LoadScaledPixmapFast(imagePaths[i], 160, 90)), vid ? QString("Slide %1 [VID]").arg(i + 1) : QString("Slide %1").arg(i + 1)));
    }
    QString fname = g_activeSource ? QFileInfo(QString::fromStdString(g_activeSource->current_ppt_file)).fileName() : "";
    statusLabel->setText(QString("Slide 1 dari %1 | %2 | Auto-Sync ON").arg(imagePaths.size()).arg(fname));
}

void PptControllerWidget::setSelectedIndex(int index) {
    thumbnailList->blockSignals(true); thumbnailList->setCurrentRow(index); thumbnailList->blockSignals(false);
    QString fname = g_activeSource ? QFileInfo(QString::fromStdString(g_activeSource->current_ppt_file)).fileName() : "";
    statusLabel->setText(QString("Slide %1 dari %2 | %3 | Auto-Sync ON").arg(index + 1).arg(thumbnailList->count()).arg(fname));
}

static const char* ppt_get_name(void* unused) { UNUSED_PARAMETER(unused); return "PowerPoint / PDF Presentation (vMix Style)"; }

static void ppt_update(void* data_ptr, obs_data_t* settings) {
    auto* data = static_cast<ppt_source_data*>(data_ptr);
    const char* file = obs_data_get_string(settings, "ppt_file");
    const char* canvaUrl = obs_data_get_string(settings, "canva_url");
    bool autoPlay = obs_data_get_bool(settings, "auto_play_video");
    bool fileChanged = (file && *file && data->current_ppt_file != file);
    data->auto_play_video = autoPlay;

    if (g_dock && g_activeSource == data) g_dock->setAutoPlayChecked(autoPlay);
    if (fileChanged) {
        data->current_ppt_file = file;
        g_activeSource = data;
        PerformPptLoad(data, false);
    }
    if (canvaUrl && *canvaUrl && data->canva_url != canvaUrl) {
        data->canva_url = canvaUrl;
        if (g_dock && g_activeSource == data) g_dock->canvaUrlInput->setText(QString::fromUtf8(canvaUrl));
    }
}

static void* ppt_create(obs_data_t* settings, obs_source_t* source) {
    auto* data = new ppt_source_data();
    data->source = source;
    // Otomatis centang semua Audio Track (Track 1-6 = 0x3F) agar tidak muncul "Unassigned Audio Source"
    obs_source_set_audio_mixers(source, 0x3F);
    { std::lock_guard<std::mutex> lock(g_sourcesMtx); g_allSources.push_back(data); }
    g_activeSource = data;
    ppt_update(data, settings);
    return data;
}

static void ppt_destroy(void* data_ptr) {
    auto* data = static_cast<ppt_source_data*>(data_ptr);
    { std::lock_guard<std::mutex> lock(g_sourcesMtx); g_allSources.erase(std::remove(g_allSources.begin(), g_allSources.end(), data), g_allSources.end()); }
    if (g_activeSource == data) g_activeSource = nullptr;
    StopAndResetVideoSource(data);
    obs_source_t* vs = data->video_source.exchange(nullptr);
    if (vs) {
        obs_source_remove_audio_capture_callback(vs, PptVideoAudioCallback, data);
        obs_source_remove_active_child(data->source, vs);
        obs_source_dec_active(vs);
        obs_source_dec_showing(vs);
        obs_source_release(vs);
    }
    obs_enter_graphics();
    if (data->static_texture) gs_texture_destroy(data->static_texture);
    obs_leave_graphics();
    delete data;
}

static void ppt_defaults(obs_data_t* settings) {
    obs_data_set_default_bool(settings, "auto_play_video", true);
}

static obs_properties_t* ppt_properties(void* unused) {
    UNUSED_PARAMETER(unused);
    obs_properties_t* props = obs_properties_create();
    obs_properties_add_path(props, "ppt_file", "File Presentasi Lokal (.pptx / .ppt / .pdf)", OBS_PATH_FILE, "Presentation Files (*.pptx *.ppt *.pdf)", NULL);
    obs_properties_add_text(props, "canva_url", "Link URL Canva (Opsional)", OBS_TEXT_DEFAULT);
    obs_properties_add_bool(props, "auto_play_video", "Auto-Play Video tertanam saat berpindah slide");
    return props;
}

// Render tanpa menahan mutex agar tidak deadlock dengan thread Audio/Record
static void ppt_render(void* data_ptr, gs_effect_t* effect) {
    UNUSED_PARAMETER(effect);
    auto* data = static_cast<ppt_source_data*>(data_ptr);
    if (data->is_blackout.load()) return;

    obs_source_t* vs = data->video_source.load();
    if (data->is_video_playing.load() && vs) {
        obs_source_video_render(vs);
        return;
    }

    if (data->static_texture) {
        obs_source_draw(data->static_texture, 0, 0, data->static_cx, data->static_cy, false);
    }
}

static uint32_t ppt_get_width(void* data_ptr) {
    auto* data = static_cast<ppt_source_data*>(data_ptr);
    obs_source_t* vs = data->video_source.load();
    if (data->is_video_playing.load() && vs) {
        uint32_t vw = obs_source_get_width(vs);
        if (vw > 0) return vw;
    }
    return data->static_texture ? data->static_cx : 1920;
}

static uint32_t ppt_get_height(void* data_ptr) {
    auto* data = static_cast<ppt_source_data*>(data_ptr);
    obs_source_t* vs = data->video_source.load();
    if (data->is_video_playing.load() && vs) {
        uint32_t vh = obs_source_get_height(vs);
        if (vh > 0) return vh;
    }
    return data->static_texture ? data->static_cy : 1080;
}

static struct obs_source_info ppt_source_info = {};

bool obs_module_load(void) {
    ppt_source_info.id = "vmix_ppt_source";
    ppt_source_info.type = OBS_SOURCE_TYPE_INPUT;
    ppt_source_info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE;
    ppt_source_info.get_name = ppt_get_name;
    ppt_source_info.create = ppt_create;
    ppt_source_info.destroy = ppt_destroy;
    ppt_source_info.update = ppt_update;
    ppt_source_info.get_defaults = ppt_defaults;
    ppt_source_info.get_properties = ppt_properties;
    ppt_source_info.video_render = ppt_render;
    ppt_source_info.get_width = ppt_get_width;
    ppt_source_info.get_height = ppt_get_height;
    obs_register_source(&ppt_source_info);

    QMainWindow* mainWin = static_cast<QMainWindow*>(obs_frontend_get_main_window());
    if (mainWin) {
        g_dock = new PptControllerWidget(mainWin);
        obs_frontend_add_dock_by_id("vmix_ppt_dock", "PPT & PDF Controller v1.5 (vMix Style)", g_dock);
    }

    g_keyboardHook = SetWindowsHookEx(WH_KEYBOARD_LL, LowLevelKeyboardProc, GetModuleHandle(NULL), 0);

    g_watcherRunning = true;
    g_watcherThread = std::thread([]() {
        while (g_watcherRunning) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2000));
            if (g_activeSource && !g_activeSource->is_canva_mode.load() && !g_activeSource->current_ppt_file.empty()) {
                uint64_t mod = GetFileLastWriteTime(g_activeSource->current_ppt_file);
                if (mod > 0 && g_activeSource->last_write_time > 0 && mod > g_activeSource->last_write_time) {
                    g_activeSource->last_write_time = mod;
                    QMetaObject::invokeMethod(qApp, []() { ppt_reload_current(); }, Qt::QueuedConnection);
                }
            }
        }
    });
    return true;
}

void obs_module_unload(void) {
    g_loadGeneration++;
    g_watcherRunning = false;
    if (g_watcherThread.joinable()) g_watcherThread.join();
    if (g_keyboardHook) { UnhookWindowsHookEx(g_keyboardHook); g_keyboardHook = NULL; }
}
// === END OF FILE ===
