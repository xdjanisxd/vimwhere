#include "KWinBridge.h"

#include <QDBusConnection>
#include <QCoreApplication>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QDBusReply>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonParseError>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTemporaryFile>

KWinBridge::KWinBridge(QObject *parent) : QObject(parent) {}

KWinBridge::~KWinBridge() {
    if (!m_loaded) return;
    QDBusInterface scripting(QStringLiteral("org.kde.KWin"), QStringLiteral("/Scripting"),
        QStringLiteral("org.kde.kwin.Scripting"), QDBusConnection::sessionBus());
    scripting.call(QStringLiteral("unloadScript"), QStringLiteral("vimwhere-runtime"));
}

bool KWinBridge::start() {
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        m_error = QStringLiteral("Session D-Bus is unavailable: %1").arg(bus.lastError().message());
        return false;
    }
    if (!bus.registerService(QStringLiteral("org.kde.Vimwhere"))) {
        m_error = QStringLiteral("Cannot own org.kde.Vimwhere; another Vimwhere instance may be running");
        if (!bus.lastError().message().isEmpty()) m_error += QStringLiteral(": ") + bus.lastError().message();
        return false;
    }
    if (!bus.registerObject(QStringLiteral("/Vimwhere"), this,
            QDBusConnection::ExportScriptableSlots)) {
        m_error = QStringLiteral("Cannot export KWin bridge: %1").arg(bus.lastError().message());
        return false;
    }
#ifdef VIMWHERE_LIVE_RELOAD
    const QString path = QStringLiteral(":/vimwhere/kwin/main.js");
#else
    QString path = QStandardPaths::locate(QStandardPaths::GenericDataLocation,
        QStringLiteral("vimwhere/kwin/main.js"));
    if (path.isEmpty()) path = QStringLiteral(VIMWHERE_SOURCE_DIR "/kwin/main.js");
#endif
    if (!QFileInfo::exists(path)) {
        m_error = QStringLiteral("KWin script was not found: %1").arg(path);
        return false;
    }
    QDBusInterface scripting(QStringLiteral("org.kde.KWin"), QStringLiteral("/Scripting"),
        QStringLiteral("org.kde.kwin.Scripting"), bus);
    if (!scripting.isValid()) {
        m_error = QStringLiteral("KWin scripting D-Bus interface unavailable: %1")
                      .arg(scripting.lastError().message());
        return false;
    }
    QFile source(path);
    if (!source.open(QIODevice::ReadOnly)) {
        m_error = QStringLiteral("Cannot read KWin script: %1").arg(source.errorString());
        return false;
    }
    QByteArray scriptText = source.readAll();
    scriptText.replace("__VIMWHERE_BUS_NAME__", bus.baseService().toUtf8());
    scriptText.replace("__VIMWHERE_PID__", QByteArray::number(QCoreApplication::applicationPid()));
#ifdef VIMWHERE_LIVE_RELOAD
    // Use one session-local path even when systemd stops the process without running destructors.
    const QString runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if (runtime.isEmpty()) {
        m_error = QStringLiteral("Cannot find session runtime storage for the KWin script");
        return false;
    }
    const QString scriptPath = runtime + QStringLiteral("/vimwhere-runtime.js");
    QSaveFile scriptFile(scriptPath);
    if (!scriptFile.open(QIODevice::WriteOnly) || scriptFile.write(scriptText) != scriptText.size() || !scriptFile.commit()) {
        m_error = QStringLiteral("Cannot stage KWin script in session runtime storage: %1").arg(scriptFile.errorString());
        return false;
    }
#else
    m_scriptFile = std::make_unique<QTemporaryFile>(QDir::tempPath() + QStringLiteral("/vimwhere-XXXXXX.js"));
    if (!m_scriptFile->open() || m_scriptFile->write(scriptText) != scriptText.size() || !m_scriptFile->flush()) {
        m_error = QStringLiteral("Cannot stage KWin script in temporary storage");
        return false;
    }
    const QString scriptPath = m_scriptFile->fileName();
#endif
    // A previous process may have crashed without unloading its runtime script.
    scripting.call(QStringLiteral("unloadScript"), QStringLiteral("vimwhere-runtime"));
    QDBusReply<int> loaded = scripting.call(QStringLiteral("loadScript"), scriptPath,
        QStringLiteral("vimwhere-runtime"));
    if (!loaded.isValid() || loaded.value() < 0) {
        m_error = QStringLiteral("KWin refused script: %1").arg(loaded.error().message());
        return false;
    }
    m_loaded = true;
    QDBusInterface script(QStringLiteral("org.kde.KWin"),
        QStringLiteral("/Scripting/Script%1").arg(loaded.value()),
        QStringLiteral("org.kde.kwin.Script"), bus);
    QDBusMessage started = script.call(QStringLiteral("run"));
    if (started.type() == QDBusMessage::ErrorMessage) {
        m_error = QStringLiteral("KWin script failed to run: %1").arg(started.errorMessage());
        return false;
    }
    return true;
}

void KWinBridge::Snapshot(const QString &json) {
    QJsonParseError error;
    const auto doc = QJsonDocument::fromJson(json.toUtf8(), &error);
    if (error.error != QJsonParseError::NoError || !doc.isObject()) {
        m_error = QStringLiteral("Invalid KWin snapshot: %1").arg(error.errorString());
        return;
    }
    const auto object = doc.object();
    if (!object.value(QStringLiteral("windows")).isArray() ||
        !object.value(QStringLiteral("screens")).isArray()) {
        m_error = QStringLiteral("Incomplete KWin snapshot");
        return;
    }
    m_snapshot = object;
    const auto cursor = object.value(QStringLiteral("cursor")).toArray();
    if (cursor.size() == 2)
        m_cursorPosition = QPointF(cursor[0].toDouble(), cursor[1].toDouble());
    if (!m_ready) {
        m_ready = true;
        emit readyChanged(true);
    }
    emit snapshotChanged();
}

void KWinBridge::CursorPosition(const QString &json) {
    const auto value = QJsonDocument::fromJson(json.toUtf8()).array();
    if (value.size() == 2 && value[0].isDouble() && value[1].isDouble())
        m_cursorPosition = QPointF(value[0].toDouble(), value[1].toDouble());
}

QByteArray KWinBridge::activationScript(const QString &windowId) {
    const QByteArray encodedId = QJsonDocument(QJsonArray{windowId}).toJson(QJsonDocument::Compact);
    return "const targetId = " + encodedId + "[0];\n"
           "for (const w of workspace.stackingOrder) {\n"
           "    if (!w || String(w.internalId) !== targetId) continue;\n"
           "    if (!w.deleted && !w.minimized && !w.hidden) workspace.activeWindow = w;\n"
           "    break;\n"
           "}\n";
}

bool KWinBridge::activateWindow(const QString &windowId) {
    if (windowId.isEmpty()) return false;
    emit windowActivationRequested(windowId);
    if (!m_loaded) return false;
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) return false;
    QDBusInterface scripting(QStringLiteral("org.kde.KWin"), QStringLiteral("/Scripting"),
        QStringLiteral("org.kde.kwin.Scripting"), bus);
    if (!scripting.isValid()) return false;
    QTemporaryFile scriptFile(QDir::tempPath() + QStringLiteral("/vimwhere-activate-XXXXXX.js"));
    const QByteArray scriptText = activationScript(windowId);
    if (!scriptFile.open() || scriptFile.write(scriptText) != scriptText.size() || !scriptFile.flush())
        return false;
    scripting.call(QStringLiteral("unloadScript"), QStringLiteral("vimwhere-activate"));
    QDBusReply<int> loaded = scripting.call(QStringLiteral("loadScript"), scriptFile.fileName(),
        QStringLiteral("vimwhere-activate"));
    if (!loaded.isValid() || loaded.value() < 0) return false;
    QDBusInterface script(QStringLiteral("org.kde.KWin"),
        QStringLiteral("/Scripting/Script%1").arg(loaded.value()),
        QStringLiteral("org.kde.kwin.Script"), bus);
    QDBusMessage started = script.call(QStringLiteral("run"));
    scripting.call(QStringLiteral("unloadScript"), QStringLiteral("vimwhere-activate"));
    return started.type() != QDBusMessage::ErrorMessage;
}
