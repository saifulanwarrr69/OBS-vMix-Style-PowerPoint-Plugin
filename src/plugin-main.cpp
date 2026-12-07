#include <obs-module.h>
#include <obs-frontend-api.h>
#include <util/platform.h>

#include <QDockWidget>
#include <QListWidget>
#include <QPushButton>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QMainWindow>
#include <QIcon>
#include <QPixmap>
#include <QImage>
#include <QApplication>

#include <windows.h>
#include <oleauto.h>
#include <string>
#include <vector>
#include <filesystem>
#include <algorithm>
#include <thread>
#include <atomic>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-vmix-ppt", "en-US")

namespace fs = std::filesystem;

struct ppt_source_data;
static ppt_source_data* g_activeSource = nullptr;
static HHOOK g_keyboardHook = NULL;
static bool g_pointerEnabled = true;
static std::atomic<bool> g_watcherRunning{false};
static std::thread g_watcherThread;

void ppt_next_slide();
void ppt_prev_slide();
void ppt_reload_current();

LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && g_pointerEnabled && wParam == WM_KEYDOWN) {
        KBDLLHOOKSTRUCT* pKey = (KBDLLHOOKSTRUCT*)lParam;
        if (pKey->vkCode == VK_NEXT || pKey->vkCode == VK_RIGHT) {
            QMetaObject::invokeMethod(qApp, []() { ppt_next_slide(); }, Qt::QueuedConnection);
            return 1;
        } else if (pKey->vkCode == VK_PRIOR || pKey->vkCode == VK_LEFT) {
            QMetaObject::invokeMethod(qApp, []() { ppt_prev_slide(); }, Qt::QueuedConnection);
            return 1;
        }
    }
    return CallNextHookEx(g_keyboardHook, nCode, wParam, lParam);
}

class PptControllerDock : public QDockWidget {
public:
    QListWidget* thumbnailList;
    QLabel* statusLabel;
    QLabel* activePreviewLabel;
    QLabel* nextPreviewLabel;
    QPushButton* btnPointer;
    QPushButton* btnBlackout;
    QPushButton* btnReload;

    PptControllerDock(QWidget* parent = nullptr);
    void loadThumbnails(const std::vector<std::string>& imagePaths);
    void updateDualPreview(const std::vector<std::string>& imagePaths, int currentIndex);
    void setSelectedIndex(int index);
    void setStatusText(const QString& text);
};

static PptControllerDock* g_dock = nullptr;

struct ppt_source_data {
    obs_source_t* source;
    gs_texture_t* static_texture = nullptr;
    uint32_t static_cx = 1920;
    uint32_t static_cy = 1080;

    gs_texture_t* live_texture = nullptr;
    uint32_t live_cx = 1920;
    uint32_t live_cy = 1080;

    std::vector<std::string> slide_paths;
    std::string current_ppt_file;
    uint64_t last_write_time = 0;
    int current_index = 0;
    bool is_blackout = false;
    bool live_anim_mode = false;
    bool is_pdf_file = false;

    HWND slideShowHwnd = NULL;
    IDispatch* pApp = nullptr;
    IDispatch* pPres = nullptr;
    IDispatch* pSlideShowView = nullptr;
};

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

static HRESULT AutoWrap(int autoType, VARIANT* pvResult, IDispatch* pDisp, LPCOLESTR ptName, int cArgs...) {
    if (!pDisp) return E_INVALIDARG;
    va_list marker;
    va_start(marker, cArgs);

    DISPPARAMS dp = { NULL, NULL, 0, 0 };
    DISPID dispidNamed = DISPID_PROPERTYPUT;
    DISPID dispID;

    HRESULT hr = pDisp->GetIDsOfNames(IID_NULL, (LPOLESTR*)&ptName, 1, LOCALE_USER_DEFAULT, &dispID);
    if (FAILED(hr)) {
        va_end(marker);
        return hr;
    }

    VARIANT* pArgs = new VARIANT[cArgs + 1];
    for (int i = 0; i < cArgs; i++) {
        pArgs[i] = va_arg(marker, VARIANT);
    }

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

static void CleanupPowerPointSession(ppt_source_data* data) {
    if (!data) return;
    if (data->pSlideShowView) {
        AutoWrap(DISPATCH_METHOD, NULL, data->pSlideShowView, L"Exit", 0);
        data->pSlideShowView->Release();
        data->pSlideShowView = nullptr;
    }
    if (data->pPres) {
        AutoWrap(DISPATCH_METHOD, NULL, data->pPres, L"Close", 0);
        data->pPres->Release();
        data->pPres = nullptr;
    }
    if (data->pApp) {
        AutoWrap(DISPATCH_METHOD, NULL, data->pApp, L"Quit", 0);
        data->pApp->Release();
        data->pApp = nullptr;
    }
    data->slideShowHwnd = NULL;
}

static std::vector<std::string> LoadAndStartLivePpt(ppt_source_data* data, const std::string& utf8FilePath, std::string& outError) {
    std::vector<std::string> results;
    if (utf8FilePath.empty()) {
        outError = "Path file kosong.";
        return results;
    }

    std::string winPathStr = utf8FilePath;
    std::replace(winPathStr.begin(), winPathStr.end(), '/', '\\');

    int wlen = MultiByteToWideChar(CP_UTF8, 0, winPathStr.c_str(), -1, NULL, 0);
    std::wstring wFilePath(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, winPathStr.c_str(), -1, &wFilePath[0], wlen);

    fs::path fsFile(wFilePath);
    if (!fs::exists(fsFile)) {
        outError = "File tidak ditemukan di disk.";
        return results;
    }

    std::wstring ext = fsFile.extension().wstring();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);
    data->is_pdf_file = (ext == L".pdf");

    CleanupPowerPointSession(data);

    wchar_t tempPath[MAX_PATH];
    GetTempPathW(MAX_PATH, tempPath);
    std::wstring outDir = std::wstring(tempPath) + L"obs_vmix_ppt_" + std::to_wstring(GetTickCount64());
    fs::create_directories(outDir);

    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

    CLSID clsid;
    if (FAILED(CLSIDFromProgID(L"PowerPoint.Application", &clsid)) ||
        FAILED(CoCreateInstance(clsid, NULL, CLSCTX_LOCAL_SERVER, IID_IDispatch, (void**)&data->pApp)) || !data->pApp) {
        outError = "Gagal menjalankan PowerPoint Desktop.";
        return results;
    }

    VARIANT argVisible; VariantInit(&argVisible); argVisible.vt = VT_I4; argVisible.lVal = -1;
    AutoWrap(DISPATCH_PROPERTYPUT, NULL, data->pApp, L"Visible", 1, argVisible);

    VARIANT argWinState; VariantInit(&argWinState); argWinState.vt = VT_I4; argWinState.lVal = 2; // Minimized
    AutoWrap(DISPATCH_PROPERTYPUT, NULL, data->pApp, L"WindowState", 1, argWinState);

    VARIANT vPresSet; VariantInit(&vPresSet);
    if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vPresSet, data->pApp, L"Presentations", 0)) && vPresSet.pdispVal) {
        IDispatch* pPresSet = vPresSet.pdispVal;

        VARIANT argWithWindow, argUntitled, argReadOnly, argFileName, vPres;
        VariantInit(&argWithWindow); argWithWindow.vt = VT_I4; argWithWindow.lVal = -1;
        VariantInit(&argUntitled);   argUntitled.vt = VT_I4;   argUntitled.lVal = 0;
        VariantInit(&argReadOnly);   argReadOnly.vt = VT_I4;   argReadOnly.lVal = -1;
        VariantInit(&argFileName);   argFileName.vt = VT_BSTR; argFileName.bstrVal = SysAllocString(wFilePath.c_str());
        VariantInit(&vPres);

        if (SUCCEEDED(AutoWrap(DISPATCH_METHOD, &vPres, pPresSet, L"Open", 4, argWithWindow, argUntitled, argReadOnly, argFileName)) && vPres.pdispVal) {
            data->pPres = vPres.pdispVal;

            int count = 0;
            VARIANT vSlides; VariantInit(&vSlides);
            if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vSlides, data->pPres, L"Slides", 0)) && vSlides.pdispVal) {
                VARIANT vCount; VariantInit(&vCount);
                if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vCount, vSlides.pdispVal, L"Count", 0))) {
                    count = vCount.lVal;
                }
                vSlides.pdispVal->Release();
            }

            VARIANT argHeight, argWidth, argFilter, argPath;
            VariantInit(&argHeight); argHeight.vt = VT_I4;   argHeight.lVal = 1080;
            VariantInit(&argWidth);  argWidth.vt = VT_I4;    argWidth.lVal = 1920;
            VariantInit(&argFilter); argFilter.vt = VT_BSTR; argFilter.bstrVal = SysAllocString(L"PNG");
            VariantInit(&argPath);   argPath.vt = VT_BSTR;   argPath.bstrVal = SysAllocString(outDir.c_str());

            HRESULT hr = AutoWrap(DISPATCH_METHOD, NULL, data->pPres, L"Export", 4, argHeight, argWidth, argFilter, argPath);
            SysFreeString(argFilter.bstrVal);
            SysFreeString(argPath.bstrVal);

            if (SUCCEEDED(hr) && count > 0) {
                for (int i = 1; i <= count; ++i) {
                    std::wstring wImg = outDir + L"\\Slide" + std::to_wstring(i) + L".PNG";
                    if (fs::exists(fs::path(wImg))) {
                        int ulen = WideCharToMultiByte(CP_UTF8, 0, wImg.c_str(), -1, NULL, 0, NULL, NULL);
                        std::string uImg(ulen - 1, 0);
                        WideCharToMultiByte(CP_UTF8, 0, wImg.c_str(), -1, &uImg[0], ulen, NULL, NULL);
                        results.push_back(uImg);
                    }
                }
            }

            if (!data->is_pdf_file && data->live_anim_mode) {
                VARIANT vSSSettings; VariantInit(&vSSSettings);
                if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vSSSettings, data->pPres, L"SlideShowSettings", 0)) && vSSSettings.pdispVal) {
                    VARIANT argShowType; VariantInit(&argShowType); argShowType.vt = VT_I4; argShowType.lVal = 2; // ppShowTypeWindow
                    AutoWrap(DISPATCH_PROPERTYPUT, NULL, vSSSettings.pdispVal, L"ShowType", 1, argShowType);

                    VARIANT vSSWin; VariantInit(&vSSWin);
                    if (SUCCEEDED(AutoWrap(DISPATCH_METHOD, &vSSWin, vSSSettings.pdispVal, L"Run", 0)) && vSSWin.pdispVal) {
                        VARIANT vHwnd; VariantInit(&vHwnd);
                        if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vHwnd, vSSWin.pdispVal, L"HWND", 0))) {
                            data->slideShowHwnd = (HWND)(INT_PTR)vHwnd.lVal;
                            SetWindowPos(data->slideShowHwnd, HWND_BOTTOM, -32000, -32000, 1920, 1080, SWP_NOACTIVATE);
                        }
                        VARIANT vView; VariantInit(&vView);
                        if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vView, vSSWin.pdispVal, L"View", 0)) && vView.pdispVal) {
                            data->pSlideShowView = vView.pdispVal;
                        }
                        vSSWin.pdispVal->Release();
                    }
                    vSSSettings.pdispVal->Release();
                }
            } else {
                CleanupPowerPointSession(data);
            }
        } else {
            outError = "PowerPoint gagal membuka file.";
            CleanupPowerPointSession(data);
        }

        SysFreeString(argFileName.bstrVal);
        pPresSet->Release();
    }

    return results;
}

static void ppt_goto_slide(ppt_source_data* data, int index) {
    if (!data || data->slide_paths.empty()) return;
    if (index < 0) index = 0;
    if (index >= (int)data->slide_paths.size()) index = (int)data->slide_paths.size() - 1;

    data->current_index = index;

    if (!data->is_pdf_file && data->pSlideShowView) {
        VARIANT argSlideNum; VariantInit(&argSlideNum); argSlideNum.vt = VT_I4; argSlideNum.lVal = index + 1;
        AutoWrap(DISPATCH_METHOD, NULL, data->pSlideShowView, L"GotoSlide", 1, argSlideNum);
    }

    QImage img(QString::fromStdString(data->slide_paths[index]));
    if (!img.isNull()) {
        QImage bgraImg = img.convertToFormat(QImage::Format_ARGB32);
        uint32_t w = static_cast<uint32_t>(bgraImg.width());
        uint32_t h = static_cast<uint32_t>(bgraImg.height());
        const uint8_t* bits = bgraImg.constBits();

        obs_enter_graphics();
        if (data->static_texture) {
            gs_texture_destroy(data->static_texture);
            data->static_texture = nullptr;
        }
        data->static_texture = gs_texture_create(w, h, GS_BGRA, 1, &bits, 0);
        data->static_cx = w;
        data->static_cy = h;
        obs_leave_graphics();
    }

    if (g_dock && g_activeSource == data) {
        g_dock->setSelectedIndex(index);
        g_dock->updateDualPreview(data->slide_paths, index);
    }
}

void ppt_next_slide() {
    if (!g_activeSource || g_activeSource->slide_paths.empty()) return;
    if (!g_activeSource->is_pdf_file && g_activeSource->live_anim_mode && g_activeSource->pSlideShowView) {
        AutoWrap(DISPATCH_METHOD, NULL, g_activeSource->pSlideShowView, L"Next", 0);
        VARIANT vCurPos; VariantInit(&vCurPos);
        if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vCurPos, g_activeSource->pSlideShowView, L"CurrentShowPosition", 0))) {
            int pos = vCurPos.lVal - 1;
            if (pos >= 0 && pos < (int)g_activeSource->slide_paths.size()) {
                g_activeSource->current_index = pos;
                if (g_dock) {
                    g_dock->setSelectedIndex(pos);
                    g_dock->updateDualPreview(g_activeSource->slide_paths, pos);
                }
            }
        }
    } else {
        int next = g_activeSource->current_index + 1;
        if (next < (int)g_activeSource->slide_paths.size()) {
            ppt_goto_slide(g_activeSource, next);
        }
    }
}

void ppt_prev_slide() {
    if (!g_activeSource || g_activeSource->slide_paths.empty()) return;
    if (!g_activeSource->is_pdf_file && g_activeSource->live_anim_mode && g_activeSource->pSlideShowView) {
        AutoWrap(DISPATCH_METHOD, NULL, g_activeSource->pSlideShowView, L"Previous", 0);
        VARIANT vCurPos; VariantInit(&vCurPos);
        if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vCurPos, g_activeSource->pSlideShowView, L"CurrentShowPosition", 0))) {
            int pos = vCurPos.lVal - 1;
            if (pos >= 0 && pos < (int)g_activeSource->slide_paths.size()) {
                g_activeSource->current_index = pos;
                if (g_dock) {
                    g_dock->setSelectedIndex(pos);
                    g_dock->updateDualPreview(g_activeSource->slide_paths, pos);
                }
            }
        }
    } else {
        int prev = g_activeSource->current_index - 1;
        if (prev >= 0) {
            ppt_goto_slide(g_activeSource, prev);
        }
    }
}

static void PerformPptLoad(ppt_source_data* data, bool preserveSlideIndex) {
    if (!data || data->current_ppt_file.empty()) return;

    int savedIndex = preserveSlideIndex ? data->current_index : 0;
    if (g_dock) {
        QMetaObject::invokeMethod(g_dock, []() {
            g_dock->setStatusText("Memuat & merender presentasi...");
        }, Qt::QueuedConnection);
    }

    std::string errMsg;
    auto paths = LoadAndStartLivePpt(data, data->current_ppt_file, errMsg);
    if (!paths.empty()) {
        data->slide_paths = paths;
        data->last_write_time = GetFileLastWriteTime(data->current_ppt_file);

        if (savedIndex >= (int)data->slide_paths.size()) savedIndex = 0;
        ppt_goto_slide(data, savedIndex);

        if (g_dock) {
            QMetaObject::invokeMethod(g_dock, [data, savedIndex]() {
                g_dock->loadThumbnails(data->slide_paths);
                g_dock->setSelectedIndex(savedIndex);
                g_dock->updateDualPreview(data->slide_paths, savedIndex);
            }, Qt::QueuedConnection);
        }
    } else {
        blog(LOG_ERROR, "[obs-vmix-ppt] %s", errMsg.c_str());
        if (g_dock) {
            QString qErr = QString::fromStdString(errMsg);
            QMetaObject::invokeMethod(g_dock, [qErr]() {
                g_dock->setStatusText("Error: " + qErr);
            }, Qt::QueuedConnection);
        }
    }
}

void ppt_reload_current() {
    if (g_activeSource) {
        PerformPptLoad(g_activeSource, true);
    }
}

PptControllerDock::PptControllerDock(QWidget* parent) : QDockWidget("PPT & PDF Controller v1.1 (vMix Style)", parent) {
    QWidget* container = new QWidget(this);
    QVBoxLayout* mainLayout = new QVBoxLayout(container);

    QHBoxLayout* dualPreviewLayout = new QHBoxLayout();

    QVBoxLayout* activeCol = new QVBoxLayout();
    QLabel* activeTitle = new QLabel("ACTIVE (LIVE)");
    activeTitle->setAlignment(Qt::AlignCenter);
    activeTitle->setStyleSheet("font-weight: bold; color: #e74c3c;");
    activePreviewLabel = new QLabel("No Slide");
    activePreviewLabel->setFixedSize(192, 108);
    activePreviewLabel->setAlignment(Qt::AlignCenter);
    activePreviewLabel->setStyleSheet("background-color: #111; border: 2px solid #e74c3c; color: #aaa;");
    activeCol->addWidget(activeTitle);
    activeCol->addWidget(activePreviewLabel, 0, Qt::AlignCenter);

    QVBoxLayout* nextCol = new QVBoxLayout();
    QLabel* nextTitle = new QLabel("NEXT SLIDE (PREVIEW)");
    nextTitle->setAlignment(Qt::AlignCenter);
    nextTitle->setStyleSheet("font-weight: bold; color: #2ecc71;");
    nextPreviewLabel = new QLabel("End of Deck");
    nextPreviewLabel->setFixedSize(192, 108);
    nextPreviewLabel->setAlignment(Qt::AlignCenter);
    nextPreviewLabel->setStyleSheet("background-color: #111; border: 2px solid #2ecc71; color: #aaa;");
    nextCol->addWidget(nextTitle);
    nextCol->addWidget(nextPreviewLabel, 0, Qt::AlignCenter);

    dualPreviewLayout->addLayout(activeCol);
    dualPreviewLayout->addLayout(nextCol);

    statusLabel = new QLabel("Belum ada file PPT / PDF dimuat.");

    thumbnailList = new QListWidget();
    thumbnailList->setViewMode(QListView::IconMode);
