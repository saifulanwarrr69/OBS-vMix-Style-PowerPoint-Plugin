#include <obs-module.h>
#include <obs-frontend-api.h>
#include <graphics/image-file.h>
#include <util/platform.h>

#include <QDockWidget>
#include <QListWidget>
#include <QPushButton>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QMainWindow>
#include <QTimer>
#include <QIcon>
#include <QPixmap>
#include <QApplication>

#include <windows.h>
#include <oleauto.h>
#include <string>
#include <vector>
#include <filesystem>
#include <algorithm>
#include <mutex>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-vmix-ppt", "en-US")

namespace fs = std::filesystem;

struct ppt_source_data;
static ppt_source_data* g_activeSource = nullptr;
static HHOOK g_keyboardHook = NULL;
static bool g_pointerEnabled = true;

void ppt_next_slide();
void ppt_prev_slide();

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
    QPushButton* btnPointer;
    QPushButton* btnBlackout;

    PptControllerDock(QWidget* parent = nullptr);
    void loadThumbnails(const std::vector<std::string>& imagePaths);
    void setSelectedIndex(int index);
    void setStatusText(const QString& text);
};

static PptControllerDock* g_dock = nullptr;

struct ppt_source_data {
    obs_source_t* source;
    gs_image_file_t current_image;
    std::vector<std::string> slide_paths;
    std::string current_ppt_file;
    int current_index = 0;
    bool is_blackout = false;
    std::mutex mtx;
};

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

static std::vector<std::string> ExportPptToPng(const std::string& utf8PptPath, std::string& outError) {
    std::vector<std::string> results;
    if (utf8PptPath.empty()) {
        outError = "Path file kosong.";
        return results;
    }

    // Konversi '/' dari OBS menjadi '\' agar dikenali Microsoft PowerPoint COM
    std::string winPathStr = utf8PptPath;
    std::replace(winPathStr.begin(), winPathStr.end(), '/', '\\');

    int wlen = MultiByteToWideChar(CP_UTF8, 0, winPathStr.c_str(), -1, NULL, 0);
    std::wstring wPptPath(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, winPathStr.c_str(), -1, &wPptPath[0], wlen);

    if (!fs::exists(fs::path(wPptPath))) {
        outError = "File tidak ditemukan di disk.";
        return results;
    }

    wchar_t tempPath[MAX_PATH];
    GetTempPathW(MAX_PATH, tempPath);
    std::wstring outDir = std::wstring(tempPath) + L"obs_vmix_ppt_" + std::to_wstring(GetTickCount64());
    fs::create_directories(outDir);

    HRESULT hrCom = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

    CLSID clsid;
    IDispatch* pApp = nullptr;
    HRESULT hr = CLSIDFromProgID(L"PowerPoint.Application", &clsid);
    if (FAILED(hr)) {
        outError = "ProgID PowerPoint.Application tidak ditemukan di Windows.";
        if (SUCCEEDED(hrCom)) CoUninitialize();
        return results;
    }

    hr = CoCreateInstance(clsid, NULL, CLSCTX_LOCAL_SERVER, IID_IDispatch, (void**)&pApp);
    if (FAILED(hr) || !pApp) {
        outError = "Gagal menjalankan proses PowerPoint (Kode: " + std::to_string(hr) + ").";
        if (SUCCEEDED(hrCom)) CoUninitialize();
        return results;
    }

    // Set Visible = msoTrue (-1) & WindowState = ppWindowMinimized (2) agar kompatibel dengan Office 365/2021
    VARIANT argVisible;
    VariantInit(&argVisible);
    argVisible.vt = VT_I4;
    argVisible.lVal = -1;
    AutoWrap(DISPATCH_PROPERTYPUT, NULL, pApp, L"Visible", 1, argVisible);

    VARIANT argWinState;
    VariantInit(&argWinState);
    argWinState.vt = VT_I4;
    argWinState.lVal = 2; // ppWindowMinimized
    AutoWrap(DISPATCH_PROPERTYPUT, NULL, pApp, L"WindowState", 1, argWinState);

    VARIANT vPresSet;
    VariantInit(&vPresSet);
    if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vPresSet, pApp, L"Presentations", 0)) && vPresSet.pdispVal) {
        IDispatch* pPresSet = vPresSet.pdispVal;

        // Open(FileName, ReadOnly=msoTrue(-1), Untitled=msoFalse(0), WithWindow=msoTrue(-1))
        VARIANT argWithWindow, argUntitled, argReadOnly, argFileName, vPres;
        VariantInit(&argWithWindow); argWithWindow.vt = VT_I4; argWithWindow.lVal = -1;
        VariantInit(&argUntitled);   argUntitled.vt = VT_I4;   argUntitled.lVal = 0;
        VariantInit(&argReadOnly);   argReadOnly.vt = VT_I4;   argReadOnly.lVal = -1;
        VariantInit(&argFileName);   argFileName.vt = VT_BSTR; argFileName.bstrVal = SysAllocString(wPptPath.c_str());
        VariantInit(&vPres);

        hr = AutoWrap(DISPATCH_METHOD, &vPres, pPresSet, L"Open", 4, argWithWindow, argUntitled, argReadOnly, argFileName);
        if (SUCCEEDED(hr) && vPres.pdispVal) {
            IDispatch* pPres = vPres.pdispVal;

            int count = 0;
            VARIANT vSlides;
            VariantInit(&vSlides);
            if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vSlides, pPres, L"Slides", 0)) && vSlides.pdispVal) {
                VARIANT vCount;
                VariantInit(&vCount);
                if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vCount, vSlides.pdispVal, L"Count", 0))) {
                    count = vCount.lVal;
                }
                vSlides.pdispVal->Release();
            }

            // Export(Path, FilterName="PNG", ScaleWidth=1920, ScaleHeight=1080)
            VARIANT argHeight, argWidth, argFilter, argPath;
            VariantInit(&argHeight); argHeight.vt = VT_I4;   argHeight.lVal = 1080;
            VariantInit(&argWidth);  argWidth.vt = VT_I4;    argWidth.lVal = 1920;
            VariantInit(&argFilter); argFilter.vt = VT_BSTR; argFilter.bstrVal = SysAllocString(L"PNG");
            VariantInit(&argPath);   argPath.vt = VT_BSTR;   argPath.bstrVal = SysAllocString(outDir.c_str());

            hr = AutoWrap(DISPATCH_METHOD, NULL, pPres, L"Export", 4, argHeight, argWidth, argFilter, argPath);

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
            } else {
                outError = "Gagal mengekspor slide ke PNG (Kode: " + std::to_string(hr) + ").";
            }

            AutoWrap(DISPATCH_METHOD, NULL, pPres, L"Close", 0);
            pPres->Release();
        } else {
            outError = "PowerPoint gagal membuka file (Kode: " + std::to_string(hr) + ").";
        }

        SysFreeString(argFileName.bstrVal);
        pPresSet->Release();
    } else {
        outError = "Gagal mengakses koleksi Presentations.";
    }

    AutoWrap(DISPATCH_METHOD, NULL, pApp, L"Quit", 0);
    pApp->Release();

    if (SUCCEEDED(hrCom)) CoUninitialize();
    return results;
}

static void ppt_load_slide_texture(ppt_source_data* data, int index) {
    if (!data || data->slide_paths.empty()) return;
    if (index < 0) index = 0;
    if (index >= (int)data->slide_paths.size()) index = (int)data->slide_paths.size() - 1;

    data->current_index = index;

    obs_enter_graphics();
    gs_image_file_free(&data->current_image);
    gs_image_file_init(&data->current_image, data->slide_paths[index].c_str());
    gs_image_file_init_texture(&data->current_image);
    obs_leave_graphics();

    if (g_dock && g_activeSource == data) {
        g_dock->setSelectedIndex(index);
    }
}

void ppt_next_slide() {
    if (g_activeSource && !g_activeSource->slide_paths.empty()) {
        int next = g_activeSource->current_index + 1;
        if (next < (int)g_activeSource->slide_paths.size()) {
            ppt_load_slide_texture(g_activeSource, next);
        }
    }
}

void ppt_prev_slide() {
    if (g_activeSource && !g_activeSource->slide_paths.empty()) {
        int prev = g_activeSource->current_index - 1;
        if (prev >= 0) {
            ppt_load_slide_texture(g_activeSource, prev);
        }
    }
}

PptControllerDock::PptControllerDock(QWidget* parent) : QDockWidget("PPT Controller (vMix Style)", parent) {
    QWidget* container = new QWidget(this);
    QVBoxLayout* mainLayout = new QVBoxLayout(container);

    statusLabel = new QLabel("Belum ada file PPT dimuat.");
    thumbnailList = new QListWidget();
    thumbnailList->setViewMode(QListView::IconMode);
    thumbnailList->setIconSize(QSize(160, 90));
    thumbnailList->setResizeMode(QListView::Adjust);
    thumbnailList->setSpacing(6);

    QHBoxLayout* btnLayout = new QHBoxLayout();
    QPushButton* btnPrev = new QPushButton("Prev");
    QPushButton* btnNext = new QPushButton("Next");
    btnBlackout = new QPushButton("Blackout");
    btnBlackout->setCheckable(true);
    btnPointer = new QPushButton("Pointer: ON");
    btnPointer->setCheckable(true);
    btnPointer->setChecked(true);

    btnLayout->addWidget(btnPrev);
    btnLayout->addWidget(btnNext);
    btnLayout->addWidget(btnBlackout);
    btnLayout->addWidget(btnPointer);

    mainLayout->addWidget(statusLabel);
    mainLayout->addWidget(thumbnailList);
    mainLayout->addLayout(btnLayout);
    setWidget(container);

    connect(thumbnailList, &QListWidget::currentRowChanged, [](int row) {
        if (g_activeSource && row >= 0) {
            ppt_load_slide_texture(g_activeSource, row);
        }
    });

    connect(btnNext, &QPushButton::clicked, []() { ppt_next_slide(); });
    connect(btnPrev, &QPushButton::clicked, []() { ppt_prev_slide(); });

    connect(btnBlackout, &QPushButton::toggled, [](bool checked) {
        if (g_activeSource) g_activeSource->is_blackout = checked;
    });

    connect(btnPointer, &QPushButton::toggled, [this](bool checked) {
        g_pointerEnabled = checked;
        btnPointer->setText(checked ? "Pointer: ON" : "Pointer: OFF");
    });
}

void PptControllerDock::setStatusText(const QString& text) {
    statusLabel->setText(text);
}

void PptControllerDock::loadThumbnails(const std::vector<std::string>& imagePaths) {
    thumbnailList->clear();
    for (size_t i = 0; i < imagePaths.size(); ++i) {
        QPixmap pix(QString::fromStdString(imagePaths[i]));
        QListWidgetItem* item = new QListWidgetItem(
            QIcon(pix.scaled(160, 90, Qt::KeepAspectRatio, Qt::SmoothTransformation)),
            QString("Slide %1").arg(i + 1)
        );
        thumbnailList->addItem(item);
    }
    statusLabel->setText(QString("Total Slide: %1").arg(imagePaths.size()));
}

void PptControllerDock::setSelectedIndex(int index) {
    thumbnailList->blockSignals(true);
    thumbnailList->setCurrentRow(index);
    thumbnailList->blockSignals(false);
    statusLabel->setText(QString("Slide %1 dari %2").arg(index + 1).arg(thumbnailList->count()));
}

static const char* ppt_get_name(void* unused) {
    UNUSED_PARAMETER(unused);
    return "PowerPoint Presentation (vMix Style)";
}

static void ppt_update(void* data_ptr, obs_data_t* settings) {
    auto* data = static_cast<ppt_source_data*>(data_ptr);
    const char* file = obs_data_get_string(settings, "ppt_file");

    if (file && *file && data->current_ppt_file != file) {
        data->current_ppt_file = file;
        g_activeSource = data;

        if (g_dock) {
            QMetaObject::invokeMethod(g_dock, []() {
                g_dock->setStatusText("Mengekspor slide PowerPoint...");
            }, Qt::QueuedConnection);
        }

        std::string errMsg;
        data->slide_paths = ExportPptToPng(file, errMsg);

        if (!data->slide_paths.empty()) {
            ppt_load_slide_texture(data, 0);
            if (g_dock) {
                QMetaObject::invokeMethod(g_dock, [data]() {
                    g_dock->loadThumbnails(data->slide_paths);
                    g_dock->setSelectedIndex(0);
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
}

static void* ppt_create(obs_data_t* settings, obs_source_t* source) {
    auto* data = new ppt_source_data();
    data->source = source;
    memset(&data->current_image, 0, sizeof(data->current_image));
    g_activeSource = data;
    ppt_update(data, settings);
    return data;
}

static void ppt_destroy(void* data_ptr) {
    auto* data = static_cast<ppt_source_data*>(data_ptr);
    if (g_activeSource == data) g_activeSource = nullptr;
    obs_enter_graphics();
    gs_image_file_free(&data->current_image);
    obs_leave_graphics();
    delete data;
}

static obs_properties_t* ppt_properties(void* unused) {
    UNUSED_PARAMETER(unused);
    obs_properties_t* props = obs_properties_create();
    obs_properties_add_path(
        props, "ppt_file", "File PowerPoint (.pptx / .ppt)",
        OBS_PATH_FILE, "PowerPoint Files (*.pptx *.ppt)", NULL
    );
    return props;
}

static void ppt_render(void* data_ptr, gs_effect_t* effect) {
    auto* data = static_cast<ppt_source_data*>(data_ptr);
    if (data->is_blackout || !data->current_image.loaded) return;

    gs_effect_set_texture(gs_effect_get_param_by_name(effect, "image"), data->current_image.texture);
    gs_draw_sprite(data->current_image.texture, 0, data->current_image.cx, data->current_image.cy);
}

static uint32_t ppt_get_width(void* data_ptr) {
    auto* data = static_cast<ppt_source_data*>(data_ptr);
    return data->current_image.loaded ? data->current_image.cx : 1920;
}

static uint32_t ppt_get_height(void* data_ptr) {
    auto* data = static_cast<ppt_source_data*>(data_ptr);
    return data->current_image.loaded ? data->current_image.cy : 1080;
}

static struct obs_source_info ppt_source_info = {};

bool obs_module_load(void) {
    ppt_source_info.id = "vmix_ppt_source";
    ppt_source_info.type = OBS_SOURCE_TYPE_INPUT;
    ppt_source_info.output_flags = OBS_SOURCE_VIDEO;
    ppt_source_info.get_name = ppt_get_name;
    ppt_source_info.create = ppt_create;
    ppt_source_info.destroy = ppt_destroy;
    ppt_source_info.update = ppt_update;
    ppt_source_info.get_properties = ppt_properties;
    ppt_source_info.video_render = ppt_render;
    ppt_source_info.get_width = ppt_get_width;
    ppt_source_info.get_height = ppt_get_height;
    obs_register_source(&ppt_source_info);

    QMainWindow* mainWin = static_cast<QMainWindow*>(obs_frontend_get_main_window());
    if (mainWin) {
        g_dock = new PptControllerDock(mainWin);
        obs_frontend_add_dock_by_id("vmix_ppt_dock", "PPT Controller (vMix Style)", g_dock);
    }

    g_keyboardHook = SetWindowsHookEx(WH_KEYBOARD_LL, LowLevelKeyboardProc, GetModuleHandle(NULL), 0);
    return true;
}

void obs_module_unload(void) {
    if (g_keyboardHook) {
        UnhookWindowsHookEx(g_keyboardHook);
        g_keyboardHook = NULL;
    }
}
