/*
    KWin - the KDE window manager
    This file is part of the KDE project.

    SPDX-FileCopyrightText: 2014 Martin Gräßlin <mgraesslin@kde.org>

    SPDX-License-Identifier: GPL-2.0-or-later
*/
#include "decorationbridge.h"

#include "decoratedwindow.h"
#include "decorations_logging.h"
#include "settings.h"
// KWin core
#include "wayland/server_decoration.h"
#include "wayland_server.h"
#include "window.h"
#include "workspace.h"

// KDecoration
#include <KDecoration3/DecoratedWindow>
#include <KDecoration3/Decoration>
#include <KDecoration3/DecorationSettings>

// Frameworks
#include <KPluginFactory>
#include <KPluginMetaData>

// Qt
#include <QMetaProperty>
#include <QPainter>
#include <QPointer>
#include <QScopeGuard>

namespace KWin
{
namespace Decoration
{

static const QString s_pluginName = QStringLiteral("org.kde.kdecoration3");
static const QString s_configKeyName = QStringLiteral("org.kde.kdecoration2");
static const QString s_defaultPlugin = QStringLiteral("org.kde.breeze");
static const QString s_fallbackPlugin = QStringLiteral("org.kde.kwin.aurorae");

static void migrateAuroraeTheme()
{
    const QString themeName = kwinApp()->config()->group(s_configKeyName).readEntry("theme");
    if (!themeName.startsWith(QLatin1StringView("__aurorae__svg__"))) {
        return;
    }

    const QString pluginName = kwinApp()->config()->group(s_configKeyName).readEntry("library");
    if (pluginName != QLatin1StringView("org.kde.kwin.aurorae")) {
        return;
    }

    kwinApp()->config()->group(s_configKeyName).writeEntry("library", "org.kde.kwin.aurorae.v2");
}

DecorationBridge::DecorationBridge()
    : m_factory(nullptr)
    , m_showToolTips(false)
    , m_settings()
    , m_noPlugin(false)
{
    migrateAuroraeTheme();
    readDecorationOptions();
}

// The factory is not deleted here: it belongs to the plugin library, not to the bridge.
DecorationBridge::~DecorationBridge() = default;

QString DecorationBridge::readPlugin()
{
    return kwinApp()->config()->group(s_configKeyName).readEntry("library", s_defaultPlugin);
}

static bool readNoPlugin()
{
    return kwinApp()->config()->group(s_configKeyName).readEntry("NoPlugin", false);
}

QString DecorationBridge::readTheme() const
{
    return kwinApp()->config()->group(s_configKeyName).readEntry("theme", m_defaultTheme);
}

void DecorationBridge::readDecorationOptions()
{
    m_showToolTips = kwinApp()->config()->group(s_configKeyName).readEntry("ShowToolTips", true);
}

bool DecorationBridge::hasPlugin()
{
    const DecorationBridge *bridge = workspace()->decorationBridge();
    if (!bridge) {
        return false;
    }
    return !bridge->m_noPlugin && bridge->m_factory;
}

QSet<KDecoration3::Style> DecorationBridge::supportedStyles()
{
    const DecorationBridge *bridge = workspace()->decorationBridge();
    if (!bridge) {
        return {};
    }
    return bridge->m_supportedStyles;
}

void DecorationBridge::leaveOperation()
{
    if (--m_operationDepth > 0 || !m_reconfigurePending) {
        return;
    }
    // The caller may still be installing a decoration created with the previous configuration.
    // Apply the newest one with a complete pass after this stack has unwound; the call is bound
    // to this object so a bridge destroyed first simply drops it.
    m_reconfigurePending = false;
    QMetaObject::invokeMethod(this, &DecorationBridge::reconfigure, Qt::QueuedConnection);
}

void DecorationBridge::init()
{
    ++m_operationDepth;
    const auto scope = qScopeGuard([this]() {
        leaveOperation();
    });
    m_noPlugin = readNoPlugin();
    if (m_noPlugin) {
        m_supportedStyles.clear();
        waylandServer()->decorationManager()->setDefaultMode(ServerSideDecorationManagerInterface::Mode::None);
        return;
    }
    m_settings = std::make_shared<KDecoration3::DecorationSettings>(this);

    const QString pluginId = readPlugin();
    if (!initPlugin(pluginId)) {
        if (s_defaultPlugin != pluginId) {
            initPlugin(s_defaultPlugin);
        }
        if (!m_factory) {
            if (s_fallbackPlugin != pluginId) {
                initPlugin(s_fallbackPlugin);
            }
        }
    }

    waylandServer()->decorationManager()->setDefaultMode(m_factory ? ServerSideDecorationManagerInterface::Mode::Server : ServerSideDecorationManagerInterface::Mode::None);
}

bool DecorationBridge::initPlugin(const QString &pluginId)
{
    const KPluginMetaData metaData = KPluginMetaData::findPluginById(s_pluginName, pluginId);
    if (!metaData.isValid()) {
        qCWarning(KWIN_DECORATIONS) << "Could not locate decoration plugin" << pluginId;
        return false;
    }
    qCDebug(KWIN_DECORATIONS) << "Trying to load decoration plugin: " << metaData.fileName();
    if (auto factoryResult = KPluginFactory::loadFactory(metaData)) {
        // Loading the same library again, under any id, returns the object already held.
        m_factory = factoryResult.plugin;
        m_plugin = pluginId;
        loadMetaData(metaData.rawData());
        return true;
    } else {
        qCWarning(KWIN_DECORATIONS) << "Error loading plugin:" << factoryResult.errorText;
        return false;
    }
}

static void recreateDecorations()
{
    QList<QPointer<Window>> windows;
    const auto snapshot = Workspace::self()->windows();
    windows.reserve(snapshot.size());
    for (Window *window : snapshot) {
        windows.append(window);
    }
    // A plugin callback can remove any window or create another. Visit only surviving
    // snapshot members, and keep the selected window alive until its callback returns.
    for (const auto &guarded : windows) {
        Window *window = guarded.data();
        if (!window || window->isDeleted()) {
            continue;
        }
        window->ref();
        const auto release = qScopeGuard([window]() {
            window->unref();
        });
        window->invalidateDecoration();
    }
}

void DecorationBridge::reconfigure()
{
    if (m_operationDepth > 0) {
        // Requested from a plugin callback inside a running operation. That operation finishes
        // with the configuration it started from; the newest one is applied afterwards.
        m_reconfigurePending = true;
        return;
    }
    ++m_operationDepth;
    const auto scope = qScopeGuard([this]() {
        leaveOperation();
    });
    readDecorationOptions();

    if (m_noPlugin != readNoPlugin()) {
        m_noPlugin = !m_noPlugin;
        // no plugin setting changed
        if (m_noPlugin) {
            // decorations disabled now
            m_plugin = QString();
            m_factory.clear();
            m_settings.reset();
            m_supportedStyles.clear();
            waylandServer()->decorationManager()->setDefaultMode(ServerSideDecorationManagerInterface::Mode::None);
        } else {
            // decorations enabled now
            init();
        }
        recreateDecorations();
        return;
    }
    if (m_noPlugin) {
        return;
    }

    const QString newPlugin = readPlugin();
    // A factory destroyed elsewhere leaves the configured plugin unavailable; load it again.
    if (newPlugin != m_plugin || (!m_noPlugin && !m_factory)) {
        if (initPlugin(newPlugin)) {
            recreateDecorations();
        }
    } else {
        // same plugin, but theme might have changed
        const QString oldTheme = m_theme;
        m_theme = readTheme();
        if (m_theme != oldTheme) {
            recreateDecorations();
        }
    }
}

void DecorationBridge::loadMetaData(const QJsonObject &object)
{
    // reset all settings
    m_recommendedBorderSize = QString();
    m_theme = QString();
    m_defaultTheme = QString();
    m_supportedStyles = {KDecoration3::Style::Titled};

    // load the settings
    const QJsonValue decoSettings = object.value(s_pluginName);
    if (decoSettings.isUndefined()) {
        // no settings
        return;
    }
    const QVariantMap decoSettingsMap = decoSettings.toObject().toVariantMap();
    if (auto it = decoSettingsMap.find(QStringLiteral("recommendedBorderSize")); it != decoSettingsMap.end()) {
        m_recommendedBorderSize = it.value().toString();
    }
    if (auto it = decoSettingsMap.find(QStringLiteral("styles")); it != decoSettingsMap.end()) {
        const QStringList styles = it->toStringList();
        for (const QString &style : styles) {
            if (style == QLatin1StringView("titled")) {
                m_supportedStyles.insert(KDecoration3::Style::Titled);
            } else if (style == QLatin1StringView("shadow")) {
                m_supportedStyles.insert(KDecoration3::Style::Shadow);
            }
        }
    }
    findTheme(decoSettingsMap);

    Q_EMIT metaDataLoaded();
}

void DecorationBridge::findTheme(const QVariantMap &map)
{
    auto it = map.find(QStringLiteral("themes"));
    if (it == map.end()) {
        return;
    }
    if (!it.value().toBool()) {
        return;
    }
    it = map.find(QStringLiteral("defaultTheme"));
    m_defaultTheme = it != map.end() ? it.value().toString() : QString();
    m_theme = readTheme();
}

std::unique_ptr<KDecoration3::DecoratedWindowPrivate> DecorationBridge::createClient(KDecoration3::DecoratedWindow *client, KDecoration3::Decoration *decoration)
{
    return std::unique_ptr<DecoratedWindowImpl>(new DecoratedWindowImpl(static_cast<Window *>(decoration->parent()), client, decoration));
}

std::unique_ptr<KDecoration3::DecorationSettingsPrivate> DecorationBridge::settings(KDecoration3::DecorationSettings *parent)
{
    return std::unique_ptr<SettingsImpl>(new SettingsImpl(parent));
}

KDecoration3::Decoration *DecorationBridge::createDecoration(Window *window, KDecoration3::Style style)
{
    if (m_noPlugin) {
        return nullptr;
    }
    if (!m_factory) {
        return nullptr;
    }
    ++m_operationDepth;
    const auto scope = qScopeGuard([this]() {
        leaveOperation();
    });
    QVariantMap args({
        {QStringLiteral("bridge"), QVariant::fromValue(this)},
        {QStringLiteral("style"), QVariant::fromValue(style)},
    });

    if (!m_theme.isEmpty()) {
        args.insert(QStringLiteral("theme"), m_theme);
    }
    QPointer<KDecoration3::Decoration> deco = m_factory->create<KDecoration3::Decoration>(window, QVariantList{args});
    if (!deco) {
        qCWarning(KWIN_DECORATIONS) << "Failed to create decoration for theme" << m_theme;
        return nullptr;
    }
    deco->setSettings(m_settings);
    deco->create();
    if (!deco || !deco->init()) {
        qCWarning(KWIN_DECORATIONS) << "Failed to initialize decoration theme" << m_theme;
        delete deco.data();
        return nullptr;
    }
    return deco.data();
}

static QString settingsProperty(const QVariant &variant)
{
    if (QLatin1StringView(variant.typeName()) == QLatin1StringView("KDecoration3::BorderSize")) {
        return QString::number(variant.toInt());
    } else if (QLatin1StringView(variant.typeName()) == QLatin1StringView("QList<KDecoration3::DecorationButtonType>")) {
        const auto &b = variant.value<QList<KDecoration3::DecorationButtonType>>();
        QString buffer;
        for (auto it = b.begin(); it != b.end(); ++it) {
            if (it != b.begin()) {
                buffer.append(QStringLiteral(", "));
            }
            buffer.append(QString::number(int(*it)));
        }
        return buffer;
    }
    return variant.toString();
}

QString DecorationBridge::supportInformation() const
{
    QString b;
    if (m_noPlugin) {
        b.append(QStringLiteral("Decorations are disabled"));
    } else {
        b.append(QStringLiteral("Plugin: %1\n").arg(m_plugin));
        b.append(QStringLiteral("Theme: %1\n").arg(m_theme));
        b.append(QStringLiteral("Plugin recommends border size: %1\n").arg(m_recommendedBorderSize.isNull() ? "No" : m_recommendedBorderSize));
        if (m_settings) {
            const QMetaObject *metaOptions = m_settings->metaObject();
            for (int i = 0; i < metaOptions->propertyCount(); ++i) {
                const QMetaProperty property = metaOptions->property(i);
                if (QLatin1StringView(property.name()) == QLatin1StringView("objectName")) {
                    continue;
                }
                b.append(QStringLiteral("%1: %2\n").arg(property.name(), settingsProperty(m_settings->property(property.name()))));
            }
        }
    }
    return b;
}

} // Decoration
} // KWin

#include "moc_decorationbridge.cpp"
