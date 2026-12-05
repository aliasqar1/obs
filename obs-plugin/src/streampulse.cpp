#include <obs-module.h>
#include <obs-frontend-api.h>

#include <QAction>
#include <QDialog>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QUrl>
#include <QDir>
#include <QVBoxLayout>
#include <QWidget>

#include <windows.h>
#include <winhttp.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

OBS_DECLARE_MODULE()
OBS_MODULE_AUTHOR("StreamPulse")

namespace {
struct Settings {
    QString endpoint;
    QString channel;
    QString token;
    bool valid() const {
        return endpoint.startsWith("https://", Qt::CaseInsensitive) &&
               !channel.isEmpty() && !token.isEmpty();
    }
};

std::mutex g_settingsMutex;
Settings g_settings;
std::atomic<bool> g_running{false};
std::atomic<bool> g_streaming{false};
std::atomic<bool> g_forceReport{false};
std::thread g_worker;
std::mutex g_wakeMutex;
std::condition_variable g_wake;
QAction *g_toolsAction = nullptr;

Settings settingsCopy()
{
    std::lock_guard<std::mutex> lock(g_settingsMutex);
    return g_settings;
}

bool saveSettings(const Settings &settings)
{
    char *rawPath = obs_module_config_path("config.json");
    if (!rawPath)
        return false;

    const QString path = QString::fromUtf8(rawPath);
    bfree(rawPath);

    QJsonObject obj;
    obj.insert("endpoint", settings.endpoint);
    obj.insert("channel", settings.channel);
    obj.insert("token", settings.token);
    const QByteArray bytes = QJsonDocument(obj).toJson(QJsonDocument::Indented);
    QDir().mkpath(QFileInfo(path).absolutePath());

    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    if (file.write(bytes) != bytes.size()) {
        file.close();
        return false;
    }
    file.close();

    {
        std::lock_guard<std::mutex> lock(g_settingsMutex);
        g_settings = settings;
    }
    g_forceReport.store(true);
    g_wake.notify_all();
    return true;
}

void loadSettings()
{
    char *rawPath = obs_module_config_path("config.json");
    if (!rawPath)
        return;
    QFile file(QString::fromUtf8(rawPath));
    bfree(rawPath);
    if (!file.open(QIODevice::ReadOnly))
        return;

    QJsonParseError error{};
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &error);
    if (error.error != QJsonParseError::NoError || !doc.isObject())
        return;

    const QJsonObject obj = doc.object();
    Settings settings;
    settings.endpoint = obj.value("endpoint").toString().trimmed();
    settings.channel = obj.value("channel").toString().trimmed().toLower();
    settings.token = obj.value("token").toString().trimmed();
    if (settings.valid()) {
        std::lock_guard<std::mutex> lock(g_settingsMutex);
        g_settings = settings;
    }
}

bool postState(const Settings &settings, bool online, bool streaming)
{
    if (!settings.valid())
        return false;

    const QUrl url(settings.endpoint);
    if (!url.isValid() || url.scheme().compare("https", Qt::CaseInsensitive) != 0)
        return false;

    const std::wstring host = url.host().toStdWString();
    QString pathText = url.path().isEmpty() ? QStringLiteral("/") : url.path();
    if (url.hasQuery())
        pathText += QStringLiteral("?") + url.query();
    const std::wstring path = pathText.toStdWString();

    QJsonObject body;
    body.insert("channel", settings.channel);
    body.insert("token", settings.token);
    body.insert("state", online ? "online" : "offline");
    body.insert("streaming", online && streaming);
    const QByteArray payload = QJsonDocument(body).toJson(QJsonDocument::Compact);

    HINTERNET session = WinHttpOpen(L"StreamPulse-OBS-Plugin/1.0",
                                    WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                    WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session)
        return false;

    WinHttpSetTimeouts(session, 5000, 5000, 5000, 5000);
    HINTERNET connection = WinHttpConnect(
        session, host.c_str(), static_cast<INTERNET_PORT>(url.port(443)), 0);
    if (!connection) {
        WinHttpCloseHandle(session);
        return false;
    }

    HINTERNET request = WinHttpOpenRequest(
        connection, L"POST", path.c_str(), nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!request) {
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    const wchar_t *headers = L"Content-Type: application/json\r\nAccept: application/json\r\n";
    BOOL ok = WinHttpSendRequest(
        request, headers, static_cast<DWORD>(-1L),
        const_cast<char *>(payload.constData()),
        static_cast<DWORD>(payload.size()),
        static_cast<DWORD>(payload.size()), 0);
    if (ok)
        ok = WinHttpReceiveResponse(request, nullptr);

    DWORD status = 0;
    DWORD statusSize = sizeof(status);
    if (ok)
        ok = WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize,
                                 WINHTTP_NO_HEADER_INDEX);

    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connection);
    WinHttpCloseHandle(session);
    return ok && status >= 200 && status < 300;
}

void workerMain()
{
    bool lastKnown = false;
    bool lastStreaming = false;
    auto lastSuccess = std::chrono::steady_clock::now() - std::chrono::seconds(120);
    auto lastAttempt = std::chrono::steady_clock::now() - std::chrono::seconds(120);

    while (g_running.load()) {
        {
            std::unique_lock<std::mutex> lock(g_wakeMutex);
            g_wake.wait_for(lock, std::chrono::seconds(1));
        }
        if (!g_running.load())
            break;

        const Settings settings = settingsCopy();
        if (!settings.valid())
            continue;

        const bool active = g_streaming.load();
        const bool changed = !lastKnown || active != lastStreaming;
        const auto now = std::chrono::steady_clock::now();
        const bool forced = g_forceReport.exchange(false);
        const bool due = !lastKnown || now - lastSuccess >= std::chrono::seconds(60);
        const bool retry = now - lastAttempt >= std::chrono::seconds(10);

        if (forced || ((changed || due || !lastKnown) && retry)) {
            lastAttempt = now;
            if (postState(settings, true, active)) {
                lastKnown = true;
                lastStreaming = active;
                lastSuccess = std::chrono::steady_clock::now();
            }
        }
    }
}

void frontendEvent(enum obs_frontend_event event, void *)
{
    if (event == OBS_FRONTEND_EVENT_STREAMING_STARTED) {
        g_streaming.store(true);
        g_forceReport.store(true);
        g_wake.notify_all();
    } else if (event == OBS_FRONTEND_EVENT_STREAMING_STOPPED) {
        g_streaming.store(false);
        g_forceReport.store(true);
        g_wake.notify_all();
    }
}

void openSettings(void *)
{
    QDialog dialog(static_cast<QWidget *>(obs_frontend_get_main_window()));
    dialog.setWindowTitle(QStringLiteral("StreamPulse برای OBS"));
    dialog.setMinimumWidth(440);

    auto *layout = new QVBoxLayout(&dialog);
    auto *status = new QLabel;
    const Settings current = settingsCopy();
    if (current.valid()) {
        status->setText(QStringLiteral("اتصال StreamPulse برای کانال «%1» تنظیم شده است.")
                            .arg(current.channel));
    } else {
        status->setText(QStringLiteral("هنوز فایل تنظیمات کانال وارد نشده است."));
    }
    status->setWordWrap(true);
    layout->addWidget(status);

    auto *help = new QLabel(QStringLiteral(
        "از داشبورد استریمر، فایل تنظیمات اختصاصی کانال با پسوند .spulse.json را دریافت کن؛ "
        "سپس آن را از دکمه زیر وارد کن. پس از این مرحله، گزارش وضعیت OBS خودکار انجام می‌شود."));
    help->setWordWrap(true);
    layout->addWidget(help);

    auto *buttons = new QHBoxLayout;
    auto *importButton = new QPushButton(QStringLiteral("وارد کردن فایل تنظیمات"));
    auto *closeButton = new QPushButton(QStringLiteral("بستن"));
    buttons->addWidget(importButton);
    buttons->addWidget(closeButton);
    layout->addLayout(buttons);

    QObject::connect(closeButton, &QPushButton::clicked, &dialog, &QDialog::accept);
    QObject::connect(importButton, &QPushButton::clicked, &dialog, [&]() {
        const QString fileName = QFileDialog::getOpenFileName(
            &dialog, QStringLiteral("انتخاب فایل تنظیمات StreamPulse"), QString(),
            QStringLiteral("StreamPulse Config (*.spulse.json *.json)"));
        if (fileName.isEmpty())
            return;

        QFile file(fileName);
        if (!file.open(QIODevice::ReadOnly)) {
            QMessageBox::warning(&dialog, QStringLiteral("StreamPulse"),
                                 QStringLiteral("فایل انتخاب‌شده قابل خواندن نیست."));
            return;
        }
        QJsonParseError error{};
        const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &error);
        if (error.error != QJsonParseError::NoError || !doc.isObject()) {
            QMessageBox::warning(&dialog, QStringLiteral("StreamPulse"),
                                 QStringLiteral("ساختار فایل تنظیمات معتبر نیست."));
            return;
        }

        const QJsonObject obj = doc.object();
        Settings imported;
        imported.endpoint = obj.value("endpoint").toString().trimmed();
        imported.channel = obj.value("channel").toString().trimmed().toLower();
        imported.token = obj.value("token").toString().trimmed();

        if (!imported.valid()) {
            QMessageBox::warning(&dialog, QStringLiteral("StreamPulse"),
                                 QStringLiteral("اطلاعات اتصال ناقص یا آدرس سایت غیرامن است."));
            return;
        }
        if (!saveSettings(imported)) {
            QMessageBox::critical(&dialog, QStringLiteral("StreamPulse"),
                                  QStringLiteral("ذخیره تنظیمات انجام نشد."));
            return;
        }
        status->setText(QStringLiteral("اتصال StreamPulse برای کانال «%1» ذخیره شد.")
                            .arg(imported.channel));
        QMessageBox::information(&dialog, QStringLiteral("StreamPulse"),
                                 QStringLiteral("تنظیمات ذخیره شد. از این پس پلاگین همراه OBS کار می‌کند."));
    });

    dialog.exec();
}
} // namespace

bool obs_module_load(void)
{
    loadSettings();
    g_streaming.store(obs_frontend_streaming_active());
    g_running.store(true);
    g_worker = std::thread(workerMain);
    obs_frontend_add_event_callback(frontendEvent, nullptr);
    g_toolsAction = static_cast<QAction *>(
        obs_frontend_add_tools_menu_qaction("StreamPulse | تنظیم اتصال"));
    if (g_toolsAction) {
        QObject::connect(g_toolsAction, &QAction::triggered, []() {
            openSettings(nullptr);
        });
    }
    blog(LOG_INFO, "[StreamPulse] OBS plugin loaded");
    return true;
}

void obs_module_unload(void)
{
    obs_frontend_remove_event_callback(frontendEvent, nullptr);
    if (g_toolsAction) {
        delete g_toolsAction;
        g_toolsAction = nullptr;
    }

    g_running.store(false);
    g_wake.notify_all();
    if (g_worker.joinable())
        g_worker.join();

    const Settings settings = settingsCopy();
    if (settings.valid())
        postState(settings, false, false);

    blog(LOG_INFO, "[StreamPulse] OBS plugin unloaded");
}
