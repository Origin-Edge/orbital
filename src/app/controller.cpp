#include <QSettings>
#include <QDate>
#include <QLocale>
#include <QCoreApplication>
#include "controller.h"

#include "../config.h"
#include "../edgeaccount.h"
#include "../nativeengine.h"
#include "../opencodeengine.h"
#include "../paths.h"
#include "../platform.h"
#include "../pluginmanager.h"
#include "../skillmanager.h"
#include "../tools.h"
#include "chatmodel.h"
#include "../llm.h"
#include <QNetworkAccessManager>

#include <QClipboard>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QJsonObject>
#include <QHash>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkReply>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTextStream>
#include <QSysInfo>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <memory>
#include <utility>
#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <appmodel.h>
#endif

static QString prettyModelName(QString name, bool *free);

AppController::AppController(QObject *parent)
    : QObject(parent)
    , m_skills(new SkillManager(this))
    , m_plugins(new PluginManager(this))
    , m_chat(new ChatModel(this))
    , m_sessions(new SessionModel(this))
    , m_nam(new QNetworkAccessManager(this))
{
    Config::ensureDefault();
    Paths::installBundledContent();
    reloadExtensions();

    const QJsonObject settings = Paths::loadSettings();
    m_directory = settings.value(QStringLiteral("lastProject")).toString();
    if (m_directory.isEmpty() || !QDir(m_directory).exists() || m_directory == QDir::homePath() || m_directory == QStringLiteral("/"))
        m_directory = Paths::noFolderDir();

    m_engines.insert(QStringLiteral("opencode"), new OpencodeEngine(m_skills, m_plugins, this));
    m_engines.insert(QStringLiteral("native"), new NativeEngine(m_skills, m_plugins, this));

    m_account = new EdgeAccount(m_nam, this);
    connect(m_account, &EdgeAccount::changed, this, &AppController::accountChanged);
    connect(m_account, &EdgeAccount::finished, this, [this](bool ok, const QString &message) {
        Q_UNUSED(ok)
        Q_EMIT toast(message);
    });
    // Developer status / package changed: providers changed, so restart the engine when idle.
    connect(m_account, &EdgeAccount::entitlementsChanged, this, [this] {
        if (m_busy.isEmpty() && m_engine)
            switchEngine(preferredEngine());
        else
            m_settingsDirty = true;
    });
    QTimer::singleShot(1500, m_account, &EdgeAccount::refreshEntitlements);

    // Limit locks expire on their own; check every half minute.
    m_lockTimer.setInterval(30 * 1000);
    connect(&m_lockTimer, &QTimer::timeout, this, &AppController::expireLocks);
    m_lockTimer.start();

    m_sessionRefresh.setSingleShot(true);
    m_sessionRefresh.setInterval(300);
    connect(&m_sessionRefresh, &QTimer::timeout, this, &AppController::refreshSessions);
    loadPromptHistory();
    loadLockedModels();
}

AppController::~AppController()
{
    for (Engine *e : std::as_const(m_engines))
        e->stop();
}

void AppController::start()
{
    switchEngine(preferredEngine());
    QTimer::singleShot(4000, this, [this] { checkForUpdates(true); });
#ifdef Q_OS_WIN
    connect(qApp, &QCoreApplication::aboutToQuit, this, [this] { runWindowsSetup(false); });
    auto *updateTimer = new QTimer(this); // uzun süre açık kalan pencerede de güncelleme denetlenir
    connect(updateTimer, &QTimer::timeout, this, [this] { if (m_updateSetup.isEmpty()) checkForUpdates(true); });
    updateTimer->start(6 * 60 * 60 * 1000);
#endif
    QTimer::singleShot(qEnvironmentVariableIsSet("ORBITAL_PUAN_TEST") ? 1500 : 120 * 1000, this, [this] { maybeSuggestReview(); });
    QTimer::singleShot(6000, this, [this] { syncOfficialSkills(); });

    auto *syncTimer = new QTimer(this);
    syncTimer->setInterval(30 * 60 * 1000);
    connect(syncTimer, &QTimer::timeout, this, &AppController::syncOfficialSkills);
    syncTimer->start();
}

void AppController::reloadExtensions()
{
    m_plugins->reload();
    m_skills->setPluginSkillRoots(m_plugins->skillRoots());
    m_skills->reload();
    Q_EMIT actionsChanged();
}

// ---------------------------------------------------------------- properties

QString AppController::engineId() const
{
    return m_engine ? m_engine->id() : QString();
}

QString AppController::projectName() const
{
    if (m_directory == Paths::noFolderDir())
        return QCoreApplication::translate("Orbital", "Klasörsüz (no-folder)");
    const QString name = QDir(m_directory).dirName();
    return name.isEmpty() ? m_directory : name;
}

bool AppController::isNoFolder() const
{
    return m_directory == Paths::noFolderDir();
}

QString AppController::modelRef() const
{
    if (!m_modelRef.isEmpty())
        return m_modelRef;
    const QString saved = Paths::loadSettings().value(QStringLiteral("model.") + engineId()).toString();
    if (!saved.isEmpty())
        return saved;
    return engineId() == QLatin1String("native") ? Config::defaultModel() : QString();
}

QString AppController::modelLabel() const
{
    const QString ref = modelRef();
    for (const QVariant &v : m_models) {
        const QVariantMap m = v.toMap();
        if (m.value(QStringLiteral("ref")).toString() == ref)
            return m.value(QStringLiteral("name")).toString();
    }
    bool free = false;
    return ref.isEmpty() ? QCoreApplication::translate("Orbital", "Model seç") : prettyModelName(ref.section(QLatin1Char('/'), 1), &free);
}

QVariantList AppController::agents() const
{
    QVariantList out;
    if (!m_engine)
        return out;
    for (const AgentInfo &a : m_engine->agents())
        out << QVariantMap{{QStringLiteral("id"), a.id}, {QStringLiteral("description"), a.description}};
    return out;
}

void AppController::setAgent(const QString &agent)
{
    if (agent == m_agent)
        return;
    m_agent = agent;
    Q_EMIT agentsChanged();
}

QVariantList AppController::actions() const
{
    QVariantList out;
    for (const PluginAction &a : m_plugins->actions())
        out << QVariantMap{{QStringLiteral("label"), a.label}, {QStringLiteral("run"), a.run},
                           {QStringLiteral("plugin"), a.pluginId}};
    return out;
}

QString AppController::themeMode() const
{
    return Paths::loadSettings().value(QStringLiteral("theme")).toString(QStringLiteral("system"));
}

void AppController::setThemeMode(const QString &mode)
{
    QJsonObject s = Paths::loadSettings();
    s.insert(QStringLiteral("theme"), mode);
    Paths::saveSettings(s);
    Q_EMIT themeModeChanged();
}

QString AppController::resolvedLanguage()
{
    const QString env = qEnvironmentVariable("ORBITAL_LANG");
    if (env == QLatin1String("tr") || env == QLatin1String("en"))
        return env;
    const QString saved = Paths::loadSettings().value(QStringLiteral("language")).toString();
    if (saved == QLatin1String("tr") || saved == QLatin1String("en"))
        return saved;
    return QLocale::system().language() == QLocale::Turkish ? QStringLiteral("tr") : QStringLiteral("en");
}

QString AppController::language() const
{
    return resolvedLanguage();
}

void AppController::setLanguage(const QString &lang)
{
    if (lang != QLatin1String("tr") && lang != QLatin1String("en"))
        return;
    QJsonObject s = Paths::loadSettings();
    s.insert(QStringLiteral("language"), lang);
    Paths::saveSettings(s);
    Q_EMIT languageChanged();
}

void AppController::setStatus(const QString &text, bool error)
{
    m_status = text;
    m_statusIsError = error;
    Q_EMIT statusChanged();
}

void AppController::setThinking(bool thinking)
{
    if (m_thinking == thinking)
        return;
    m_thinking = thinking;
    Q_EMIT thinkingChanged();
}

void AppController::setBusyFor(const QString &sid, bool busy)
{
    m_busy.insert(sid, busy);
    if (isCurrent(sid)) {
        if (!busy)
            setThinking(false);
        Q_EMIT busyChanged();
        if (!busy && !m_kuyruk.isEmpty())
            QTimer::singleShot(400, this, &AppController::sirayiIlerlet);
    }
}

void AppController::sirayiIlerlet()
{
    if (m_kuyruk.isEmpty() || busy() || m_tekrarBekliyor)
        return;
    const QString sonraki = m_kuyruk.takeFirst();
    Q_EMIT queueChanged();
    submit(sonraki);
}

void AppController::removeQueued(int index)
{
    if (index < 0 || index >= m_kuyruk.size())
        return;
    m_kuyruk.removeAt(index);
    Q_EMIT queueChanged();
}

void AppController::clearQueue()
{
    if (m_kuyruk.isEmpty())
        return;
    m_kuyruk.clear();
    Q_EMIT queueChanged();
}

// ---------------------------------------------------------------- engines

void AppController::switchEngine(const QString &id)
{
    if (m_engine) {
        disconnect(m_engine, nullptr, this, nullptr);
        m_engine->stop();
    }
    m_engine = m_engines.value(id, m_engines.value(QStringLiteral("native")));
    m_engineReady = false;
    m_sessionId.clear();
    m_sessionTitle.clear();
    m_queued.clear();
    m_kuyruk.clear();
    Q_EMIT queueChanged();
    m_busy.clear();
    m_models.clear();
    m_modelRef.clear();
    m_permissionQueue.clear();
    m_permission.clear();
    m_questionQueue.clear();
    m_question.clear();
    m_chat->clear();
    m_sessions->setRows({});
    setThinking(false);
    m_usage.clear();
    Q_EMIT engineChanged();
    Q_EMIT sessionChanged();
    Q_EMIT busyChanged();
    Q_EMIT modelsChanged();
    Q_EMIT modelChanged();
    Q_EMIT agentsChanged();
    Q_EMIT usageChanged();
    Q_EMIT permissionChanged();
    Q_EMIT questionChanged();

    QJsonObject s = Paths::loadSettings();
    s.insert(QStringLiteral("engine"), m_engine->id());
    Paths::saveSettings(s);

    connectEngine();
    setStatus(QCoreApplication::translate("Orbital", "Hazırlanıyor…"));
    m_engine->start(m_directory);
}

// Sohbet (no folder) talks to ORBITAL Web through Orbital Core. Kod uses the engine picked in
// Settings → Motor ("codeEngine"), opencode by default.
QString AppController::codeEngine() const
{
    const QString picked = Paths::loadSettings().value(QStringLiteral("codeEngine")).toString();
    return m_engines.contains(picked) ? picked : QStringLiteral("opencode");
}

QString AppController::preferredEngine() const
{
    return isNoFolder() ? QStringLiteral("native") : codeEngine();
}

void AppController::chooseEngine(const QString &id)
{
    QJsonObject s = Paths::loadSettings();
    s.insert(QStringLiteral("codeEngine"), id);
    Paths::saveSettings(s);
    Q_EMIT engineChanged();
    if (!isNoFolder())
        switchEngine(id);
}

void AppController::retryEngine()
{
    switchEngine(engineId());
}

static bool isLimitOrQuotaError(const QString &msg)
{
    const QString l = msg.toLower();
    return l.contains(QStringLiteral("too many requests"))
        || l.contains(QStringLiteral("free usage exceeded"))
        || l.contains(QStringLiteral("free usage limit reached"))
        || l.contains(QStringLiteral("free limit reached"))
        || l.contains(QStringLiteral("go limit reached"))
        || l.contains(QStringLiteral("limit reached"))
        || l.contains(QStringLiteral("usage limit"))
        || l.contains(QStringLiteral("rate limit"))
        || l.contains(QStringLiteral("rate_limit"))
        || l.contains(QStringLiteral("credit balance is too low"))
        || l.contains(QStringLiteral("quota"))
        || l.contains(QStringLiteral("resourceexhausted"))
        || l.contains(QStringLiteral("insufficient_quota"))
        || l.contains(QStringLiteral("exceeded your current quota"))
        || l.contains(QStringLiteral("no longer available"))
        || l.contains(QStringLiteral("overloaded"))
        || l.contains(QStringLiteral("billing"))
        || l.contains(QStringLiteral("429"));
}

void AppController::connectEngine()
{
    Engine *e = m_engine;
    connect(e, &Engine::ready, this, &AppController::onEngineReady);
    connect(e, &Engine::failed, this, [this](const QString &reason) {
        m_engineReady = false;
        Q_EMIT engineChanged();
        setThinking(false);
        setStatus(reason.section(QLatin1Char('\n'), 0, 0), true);
        m_chat->addError(reason);
    });
    connect(e, &Engine::statusMessage, this, [this](const QString &text) { setStatus(text); });
    connect(e, &Engine::textDelta, this, [this](const QString &sid, const QString &key, const QString &d) {
        if (!isCurrent(sid))
            return;
        setThinking(false);
        m_chat->appendText(key, d);
    });
    connect(e, &Engine::textSet, this, [this](const QString &sid, const QString &key, const QString &t) {
        if (!isCurrent(sid))
            return;
        if (!t.trimmed().isEmpty())
            setThinking(false);
        m_chat->setText(key, t);
    });
    connect(e, &Engine::reasoningDelta, this, [this](const QString &sid, const QString &key, const QString &d) {
        if (!isCurrent(sid))
            return;
        setThinking(false);
        m_chat->appendReasoning(key, d);
    });
    connect(e, &Engine::toolUpdate, this,
            [this](const QString &sid, const QString &id, const QString &name, const QJsonObject &input,
                   const QString &status, const QString &output) {
                if (!isCurrent(sid))
                    return;
                setThinking(false);
                m_chat->toolUpdate(id, name, input, status, output);
            });
    connect(e, &Engine::busyChanged, this, [this](const QString &sid, bool busy) { setBusyFor(sid, busy); });
    connect(e, &Engine::errorOccurred, this, [this](const QString &sid, const QString &message) {
        setBusyFor(sid, false);
        // Name the model that failed before a quota lock switches to a fallback.
        bool free = false;
        const QString failedModel = m_modelRef.isEmpty() ? QString() : prettyModelName(m_modelRef.section(QLatin1Char('/'), 1), &free);
        if (isLimitOrQuotaError(message)) {
            const QString onceki = m_modelRef;
            lockModel(m_modelRef, message);
            // Yedek modele geçilebildiyse hata gösterilmez; aynı mesaj yeni modelle yeniden gönderilir.
            // Sonsuz döngü olmasın diye bir kullanıcı mesajı başına en çok 3 deneme.
            if (isCurrent(sid) && m_modelRef != onceki && !m_lockedModels.contains(m_modelRef) && m_otoTekrar < 3) {
                ++m_otoTekrar;
                setThinking(false);
                m_tekrarBekliyor = true;
                QTimer::singleShot(800, this, [this] {
                    m_tekrarBekliyor = false;
                    const QString prompt = m_chat->lastUserPrompt();
                    if (prompt.isEmpty() || busy()) {
                        sirayiIlerlet();
                        return;
                    }
                    m_otoGonderim = true;
                    submit(prompt);
                    m_otoGonderim = false;
                });
                return;
            }
        }
        if (message.contains(QLatin1String("UNIQUE constraint failed")) || message.contains(QLatin1String("SQLiteError"))) {
            if (sid == m_sessionId) {
                m_sessionId.clear();
                Q_EMIT sessionChanged();
            }
        }
        if (!isCurrent(sid))
            return;
        setThinking(false);
        m_chat->addError(message, failedModel);
    });
    connect(e, &Engine::permissionRequested, this, [this](const PermissionRequest &r) {
        m_permissionQueue << r;
        if (m_permission.isEmpty()) {
            m_permission = QVariantMap{{QStringLiteral("tool"), r.title}, {QStringLiteral("detail"), r.detail}};
            Q_EMIT permissionChanged();
        }
    });
    connect(e, &Engine::questionRequested, this, [this](const QuestionRequest &r) {
        m_questionQueue << r;
        if (m_question.isEmpty()) {
            m_question = QVariantMap{{QStringLiteral("id"), r.id},
                                     {QStringLiteral("sessionId"), r.sessionId},
                                     {QStringLiteral("questions"), r.questions.toVariantList()}};
            Q_EMIT questionChanged();
        }
    });
    connect(e, &Engine::questionDismissed, this, [this](const QString &requestId) {
        for (int i = 0; i < m_questionQueue.size(); ++i) {
            if (m_questionQueue.at(i).id == requestId) {
                m_questionQueue.removeAt(i);
                break;
            }
        }
        if (m_question.value(QStringLiteral("id")).toString() == requestId) {
            if (m_questionQueue.isEmpty()) {
                m_question.clear();
            } else {
                const QuestionRequest &n = m_questionQueue.first();
                m_question = QVariantMap{{QStringLiteral("id"), n.id},
                                         {QStringLiteral("sessionId"), n.sessionId},
                                         {QStringLiteral("questions"), n.questions.toVariantList()}};
            }
            Q_EMIT questionChanged();
        }
    });
    connect(e, &Engine::usageUpdated, this, [this](const QString &sid, int in, int out, double cost) {
        if (!isCurrent(sid))
            return;
        const auto k = [](int n) { return n >= 1000 ? QStringLiteral("%1k").arg(n / 1000.0, 0, 'f', 1) : QString::number(n); };
        m_usage = cost > 0 ? QCoreApplication::translate("Orbital", "%1 bağlam · %2 çıktı · $%3").arg(k(in), k(out)).arg(cost, 0, 'f', 4)
                           : QCoreApplication::translate("Orbital", "%1 bağlam · %2 çıktı").arg(k(in), k(out));
        Q_EMIT usageChanged();
    });
    connect(e, &Engine::sessionsChanged, this, [this] { m_sessionRefresh.start(); });
}

void AppController::onEngineReady()
{
    m_engineReady = true;
    setStatus({});
    Q_EMIT engineChanged();
    Q_EMIT agentsChanged();
    if (!m_engine->agents().isEmpty() && m_agent.isEmpty())
        m_agent = m_engine->agents().first().id;
    refreshModels();
    refreshCommands();
    refreshSessions();
    if (!m_pendingHistory.isEmpty()) {
        const QString pending = m_pendingHistory;
        m_pendingHistory.clear();
        if (pending == m_sessionId)
            loadSessionHistory(pending);
    }
    if (!m_queued.isEmpty()) {
        const QString q = m_queued;
        m_queued.clear();
        submit(q);
    }
    disconnect(m_mcpConnection);
    if (auto *native = qobject_cast<NativeEngine *>(m_engine)) {
        m_mcpConnection = connect(native->tools(), &ToolRegistry::extensionsChanged, this, [this, native] {
            for (const QString &s : native->tools()->mcpStatus())
                if (s.contains(QStringLiteral("hata")))
                    Q_EMIT toast(QStringLiteral("MCP · %1").arg(s));
        });
    }
}

// "deepseek-v4.1-flash-free" / "DeepSeek V4.1 Flash Free" -> "DeepSeek 4.1 Flash" (+ free flag).
static QString prettyModelName(QString name, bool *free)
{
    static const QRegularExpression freeSuffix(QStringLiteral("[\\s_-]*free$"), QRegularExpression::CaseInsensitiveOption);
    if (free) // callers that only want the display name pass nullptr
        *free = name.contains(freeSuffix);
    name.remove(freeSuffix);
    if (!name.contains(QLatin1Char(' '))) {
        // A raw id: split into words and capitalise them.
        name.replace(QRegularExpression(QStringLiteral("[-_:/]+")), QStringLiteral(" "));
        QStringList words = name.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        for (QString &w : words) {
            if (w.isEmpty())
                continue;
            if (QRegularExpression(QStringLiteral("^\\d+(\\.\\d+)?[bkm]$"), QRegularExpression::CaseInsensitiveOption).match(w).hasMatch())
                w = w.toUpper(); // 7b -> 7B
            else
                w[0] = w.at(0).toUpper();
        }
        name = words.join(QLatin1Char(' '));
    }
    static const QList<QPair<QString, QString>> brands{
        {QStringLiteral("Deepseek"), QStringLiteral("DeepSeek")}, {QStringLiteral("Gpt"), QStringLiteral("GPT")},
        {QStringLiteral("Glm"), QStringLiteral("GLM")},           {QStringLiteral("Minimax"), QStringLiteral("MiniMax")},
        {QStringLiteral("Mimo"), QStringLiteral("MiMo")},         {QStringLiteral("Longcat"), QStringLiteral("LongCat")},
        {QStringLiteral("Openai"), QStringLiteral("OpenAI")},     {QStringLiteral("Xai"), QStringLiteral("xAI")},
        {QStringLiteral("Vl"), QStringLiteral("VL")},
    };
    for (const auto &[from, to] : brands)
        name.replace(QRegularExpression(QStringLiteral("\\b%1\\b").arg(from)), to);
    // "V4.1" -> "4.1" (keep model families like "V3" only when followed by a version dot or digit run)
    name.replace(QRegularExpression(QStringLiteral("\\bV(\\d)")), QStringLiteral("\\1"));
    return name.simplified();
}

static QString prettyProviderName(const QString &id, const QString &name)
{
    static const QHash<QString, QString> headings{
        {QStringLiteral("opencode"), QStringLiteral("ORBITAL Code")},
        {QStringLiteral("orbital-web"), QStringLiteral("ORBITAL Web")},
        {QStringLiteral("gemini"), QCoreApplication::translate("Orbital", "Google Modelleri")},
        {QStringLiteral("google"), QCoreApplication::translate("Orbital", "Google Modelleri")},
        {QStringLiteral("openai"), QCoreApplication::translate("Orbital", "OpenAI Modelleri")},
        {QStringLiteral("anthropic"), QCoreApplication::translate("Orbital", "Anthropic Modelleri")},
        {QStringLiteral("openrouter"), QCoreApplication::translate("Orbital", "OpenRouter Modelleri")},
        {QStringLiteral("deepseek"), QCoreApplication::translate("Orbital", "DeepSeek Modelleri")},
        {QStringLiteral("groq"), QCoreApplication::translate("Orbital", "Groq Modelleri")},
        {QStringLiteral("mistral"), QCoreApplication::translate("Orbital", "Mistral Modelleri")},
        {QStringLiteral("xai"), QCoreApplication::translate("Orbital", "xAI Modelleri")},
    };
    return headings.value(id, name + QStringLiteral(" Modelleri"));
}

void AppController::refreshModels()
{
    Engine *engine = m_engine;
    engine->listModels([this, engine](const QList<ModelChoice> &models) {
        if (engine != m_engine)
            return;
        m_models.clear();
        // ORBITAL's own (free) models always head the list; other providers keep their order.
        // Sohbet lists only ORBITAL Web (yz.oedge.xyz); Kod never does (it has no tools).
        const bool chat = isNoFolder();
        QList<ModelChoice> ordered;
        // Kod (ORBITAL Code): the opencode models first, then the user's own API providers.
        for (const ModelChoice &m : models)
            if (chat ? m.provider == QLatin1String("orbital-web") : m.provider == QLatin1String("opencode"))
                ordered << m;
        if (!chat)
            for (const ModelChoice &m : models)
                if (m.provider != QLatin1String("opencode") && m.provider != QLatin1String("orbital-web"))
                    ordered << m;
        for (const ModelChoice &m : std::as_const(ordered)) {
            bool free = false;
            const QString pretty = prettyModelName(m.name.isEmpty() ? m.model : m.name, &free);
            m_models << QVariantMap{{QStringLiteral("ref"), m.ref()},
                                    {QStringLiteral("provider"), prettyProviderName(m.provider, m.providerName)},
                                    {QStringLiteral("model"), m.model},
                                    {QStringLiteral("name"), pretty},
                                    {QStringLiteral("free"), free || m.provider == QLatin1String("opencode")},
                                    {QStringLiteral("locked"), m_lockedModels.contains(m.ref())},
                                    {QStringLiteral("lockText"), lockText(m.ref())}};
        }
        QString wanted = Paths::loadSettings().value(modelSettingKey()).toString();
        if (wanted.isEmpty())
            wanted = chat ? QStringLiteral("orbital-web/orbital:fast")
                          : engine->id() == QLatin1String("native") ? Config::defaultModel() : QString();
        bool found = false;
        for (const ModelChoice &m : std::as_const(ordered))
            found = found || m.ref() == wanted;
        m_modelRef = found ? wanted : QString();
        if (m_modelRef.isEmpty() || m_lockedModels.contains(m_modelRef)) {
            const QString fallback = fallbackModel();
            if (!fallback.isEmpty())
                m_modelRef = fallback;
            else if (m_modelRef.isEmpty() && !ordered.isEmpty())
                m_modelRef = ordered.first().ref();
        }
        Q_EMIT modelsChanged();
        Q_EMIT modelChanged();
        if (models.isEmpty())
            Q_EMIT toast(m_account->signedIn()
                             ? QCoreApplication::translate("Orbital", "Hiç model bulunamadı. İnternet bağlantını kontrol et.")
                             : QCoreApplication::translate("Orbital", "Model yok: EdgeAccount ile giriş yap ya da Ayarlar → Sağlayıcılar'dan API anahtarı ekle."));
    });
}

void AppController::setModel(const QString &ref)
{
    m_modelRef = ref;
    QJsonObject s = Paths::loadSettings();
    s.insert(modelSettingKey(), ref);
    Paths::saveSettings(s);
    if (engineId() == QLatin1String("native") && !isNoFolder())
        Config::setDefaultModel(ref);
    Q_EMIT modelChanged();
}

void AppController::refreshCommands()
{
    Engine *engine = m_engine;
    engine->listCommands([this, engine](const QList<CommandDef> &defs) {
        if (engine != m_engine)
            return;
        m_commands.clear();

        static const struct BuiltinCmd {
            const char *name;
            const char *desc;
        } kBuiltins[] = {
            {"yayinla", QT_TRANSLATE_NOOP("Orbital", "Siteyi sites.oedge.xyz'de yayınla (Kod: projenin index.html'i, Sohbet: son HTML)")},
            {"publish", QT_TRANSLATE_NOOP("Orbital", "Siteyi sites.oedge.xyz'de yayınla (Kod: projenin index.html'i, Sohbet: son HTML)")},
            {"yardim", QT_TRANSLATE_NOOP("Orbital", "Tüm / komutlarını ve özellikleri listele")},
            {"help", QT_TRANSLATE_NOOP("Orbital", "Tüm / komutlarını ve özellikleri listele")},
            {"temizle", QT_TRANSLATE_NOOP("Orbital", "Sohbeti temizle ve yeni oturum başlat")},
            {"clear", QT_TRANSLATE_NOOP("Orbital", "Sohbeti temizle ve yeni oturum başlat")},
            {"model", QT_TRANSLATE_NOOP("Orbital", "Aktif modeli göster veya değiştir (Örn: /model deepseek)")},
            {"models", QT_TRANSLATE_NOOP("Orbital", "Tüm modelleri ve kilit durumlarını listele")},
            {"kilit-ac", QT_TRANSLATE_NOOP("Orbital", "Kotası dolan modelin kilidini kaldır (/kilit-ac hepsi)")},
            {"unlock", QT_TRANSLATE_NOOP("Orbital", "Kotası dolan modelin kilidini kaldır (/unlock all)")},
            {"durum", QT_TRANSLATE_NOOP("Orbital", "Proje, aktif model, çalışma modu ve sistem durumunu göster")},
            {"status", QT_TRANSLATE_NOOP("Orbital", "Proje, aktif model, çalışma modu ve sistem durumunu göster")},
            {"oto", QT_TRANSLATE_NOOP("Orbital", "Oto-modu aç/kapat (İzin sormadan komut ve dosya işlemi)")},
            {"auto", QT_TRANSLATE_NOOP("Orbital", "Oto-modu aç/kapat (İzin sormadan komut ve dosya işlemi)")},
            {"mod", QT_TRANSLATE_NOOP("Orbital", "Çalışma modunu değiştir (Örn: /mod build veya /mod plan)")},
            {"agent", QT_TRANSLATE_NOOP("Orbital", "Çalışma modunu değiştir (Örn: /agent build veya /agent plan)")},
            {"kaydet", QT_TRANSLATE_NOOP("Orbital", "Sohbeti Markdown (.md) dosyası olarak projeye kaydet")},
            {"export", QT_TRANSLATE_NOOP("Orbital", "Sohbeti Markdown (.md) dosyası olarak projeye kaydet")},
            {"ozet", QT_TRANSLATE_NOOP("Orbital", "Sohbeti özetleyerek bağlam boyutunu küçült")},
            {"compact", QT_TRANSLATE_NOOP("Orbital", "Sohbeti özetleyerek bağlam boyutunu küçült")},
            {"incele", QT_TRANSLATE_NOOP("Orbital", "Git diff değişikliklerini incele ve hata/risk raporla")},
            {"review", QT_TRANSLATE_NOOP("Orbital", "Git diff değişikliklerini incele ve hata/risk raporla")},
            {"duzelt", QT_TRANSLATE_NOOP("Orbital", "Belirtilen hatayı veya kodu analiz edip onar (/duzelt <hata>)")},
            {"fix", QT_TRANSLATE_NOOP("Orbital", "Belirtilen hatayı veya kodu analiz edip onar (/fix <hata>)")},
            {"commit", QT_TRANSLATE_NOOP("Orbital", "Git değişikliklerine göre Conventional Commit öner")},
            {"test", QT_TRANSLATE_NOOP("Orbital", "Seçilen dosya veya fonksiyon için birim testleri yaz")},
            {"dokuman", QT_TRANSLATE_NOOP("Orbital", "Kod için açıklayıcı dokümantasyon üret")},
            {"docs", QT_TRANSLATE_NOOP("Orbital", "Kod için açıklayıcı dokümantasyon üret")}
        };
        for (const auto &b : kBuiltins) {
            m_commands << QVariantMap{{QStringLiteral("name"), QString::fromUtf8(b.name)},
                                      {QStringLiteral("description"), QCoreApplication::translate("Orbital", b.desc)},
                                      {QStringLiteral("source"), QStringLiteral("command")}};
        }

        for (const Skill &s : m_skills->skills())
            if (s.enabled)
                m_commands << QVariantMap{{QStringLiteral("name"), s.name}, {QStringLiteral("description"), s.description},
                                          {QStringLiteral("source"), QStringLiteral("skill")}};
        for (const CommandDef &d : defs) {
            bool exists = false;
            for (const QVariant &existing : std::as_const(m_commands)) {
                if (existing.toMap().value(QStringLiteral("name")).toString() == d.name) {
                    exists = true;
                    break;
                }
            }
            if (!exists)
                m_commands << QVariantMap{{QStringLiteral("name"), d.name}, {QStringLiteral("description"), d.description},
                                          {QStringLiteral("source"), d.source}};
        }
        Q_EMIT commandsChanged();
    });
}

void AppController::refreshSessions()
{
    if (!m_engine || !m_engineReady)
        return;
    Engine *engine = m_engine;
    engine->listSessions([this, engine](const QList<SessionInfo> &list) {
        if (engine != m_engine)
            return;
        QList<SessionModel::Row> rows;
        for (const SessionInfo &s : list)
            rows << SessionModel::Row{s.id, s.title, s.updated, s.directory};
        m_sessions->setRows(rows);
        Q_EMIT projectsChanged();
        if (!m_sessionId.isEmpty()) {
            const QString t = m_sessions->titleOf(m_sessionId);
            if (!t.isEmpty() && t != m_sessionTitle) {
                m_sessionTitle = t;
                Q_EMIT sessionChanged();
            }
        }
    });
}

// ---------------------------------------------------------------- chat

void AppController::newChat()
{
    clearQueue();  // sıradaki mesajlar önceki sohbete aitti
    m_sessionId.clear();
    m_sessionTitle.clear();
    m_chat->clear();
    m_usage.clear();
    m_questionQueue.clear();
    m_question.clear();
    setThinking(false);
    Q_EMIT sessionChanged();
    Q_EMIT busyChanged();
    Q_EMIT usageChanged();
    Q_EMIT questionChanged();
}

void AppController::openSession(const QString &id)
{
    if (!m_engine || id == m_sessionId)
        return;
    clearQueue();  // sıradaki mesajlar önceki sohbete aitti

    const QString sessionDir = m_sessions->directoryOf(id);
    if (!sessionDir.isEmpty() && sessionDir != m_directory && (sessionDir == Paths::noFolderDir() || QDir(sessionDir).exists())) {
        m_directory = sessionDir;
        rememberProject(sessionDir);
        Q_EMIT projectChanged();
        Q_EMIT projectsChanged();
        // The engine restarts for the other project (Sohbet and Kod may even use different
        // engines): load the history once it is ready.
        // (Set before starting: the native engine reports ready synchronously.)
        m_engineReady = false;
        m_pendingHistory = id;
        Q_EMIT engineChanged();
        if (m_engine->id() != preferredEngine())
            switchEngine(preferredEngine());
        else
            m_engine->start(m_directory);
    }

    m_sessionId = id;
    m_sessionTitle = m_sessions->titleOf(id);
    m_usage.clear();
    m_chat->clear();
    m_questionQueue.clear();
    m_question.clear();
    setThinking(false);
    Q_EMIT sessionChanged();
    Q_EMIT busyChanged();
    Q_EMIT usageChanged();
    Q_EMIT questionChanged();
    if (m_pendingHistory != id)
        loadSessionHistory(id);
}

void AppController::loadSessionHistory(const QString &id)
{
    m_engine->loadHistory(id, [this, id](const QJsonArray &items) {
        if (id != m_sessionId)
            return;
        m_chat->addHistory(items);
        setThinking(m_busy.value(id));
        Q_EMIT scrollToEnd();
    });
}

void AppController::deleteSession(const QString &id)
{
    if (!m_engine)
        return;
    m_engine->deleteSession(id, [this, id](const QString &) {
        if (id == m_sessionId)
            newChat();
        refreshSessions();
    });
}

void AppController::setProject(const QUrl &folder)
{
    const QString dir = folder.isLocalFile() ? folder.toLocalFile() : folder.toString();
    if (dir.isEmpty() || dir == m_directory)
        return;
    m_directory = dir;
    rememberProject(dir);

    Q_EMIT projectChanged();
    Q_EMIT projectsChanged();
    switchEngine(preferredEngine());
}

// Saves the open folder. The recent list keeps its order (a folder you switch to doesn't
// jump to the top, so the sidebar doesn't shift under the cursor); new folders go first.
void AppController::rememberProject(const QString &dir)
{
    QJsonObject s = Paths::loadSettings();
    s.insert(QStringLiteral("lastProject"), dir);
    if (dir != Paths::noFolderDir())
        s.insert(QStringLiteral("lastCodeProject"), dir);
    QStringList paths;
    for (const QJsonValue &v : s.value(QStringLiteral("recentProjects")).toArray()) {
        const QString p = v.toString();
        if (!paths.contains(p) && (p == Paths::noFolderDir() || QDir(p).exists()))
            paths << p;
    }
    if (!paths.contains(dir))
        paths.prepend(dir);
    while (paths.size() > 20)
        paths.removeLast();
    s.insert(QStringLiteral("recentProjects"), QJsonArray::fromStringList(paths));
    Paths::saveSettings(s);
}

bool AppController::openCodeMode()
{
    const QJsonObject s = Paths::loadSettings();
    QString path = s.value(QStringLiteral("lastCodeProject")).toString();
    if (path.isEmpty() || path == Paths::noFolderDir() || !QDir(path).exists()) {
        path.clear();
        for (const QVariant &v : projects())
            if (!v.toMap().value(QStringLiteral("isNoFolder")).toBool()) {
                path = v.toMap().value(QStringLiteral("path")).toString();
                break;
            }
    }
    if (path.isEmpty())
        return false;
    openProjectPath(path);
    return true;
}

void AppController::openProjectPath(const QString &path)
{
    setProject(QUrl::fromLocalFile(path));
}

void AppController::openNoFolderProject()
{
    setProject(QUrl::fromLocalFile(Paths::noFolderDir()));
}

void AppController::removeRecentProject(const QString &path)
{
    QJsonObject s = Paths::loadSettings();
    QJsonArray recents = s.value(QStringLiteral("recentProjects")).toArray();
    QStringList paths;
    for (const QJsonValue &v : recents) {
        const QString p = v.toString();
        if (p != path)
            paths << p;
    }
    s.insert(QStringLiteral("recentProjects"), QJsonArray::fromStringList(paths));
    Paths::saveSettings(s);
    Q_EMIT projectsChanged();
}

void AppController::setProjectFilter(const QString &filter)
{
    if (m_projectFilter == filter)
        return;
    m_projectFilter = filter;
    Q_EMIT projectFilterChanged();
}

QVariantList AppController::projects() const
{
    QVariantList list;
    QSet<QString> seen;
    const QString noFolder = Paths::noFolderDir();

    QHash<QString, int> counts;
    for (const SessionModel::Row &r : m_sessions->allRows()) {
        if (!r.directory.isEmpty())
            counts[r.directory]++;
    }

    auto addProject = [&](const QString &path) {
        if (path.isEmpty() || seen.contains(path))
            return;
        if (path != noFolder && !QDir(path).exists())
            return;
        seen.insert(path);
        const bool isNo = (path == noFolder);
        const QString name = isNo ? QCoreApplication::translate("Orbital", "Klasörsüz (no-folder)") : QDir(path).dirName();
        list.append(QVariantMap{
            {QStringLiteral("name"), name.isEmpty() ? path : name},
            {QStringLiteral("path"), path},
            {QStringLiteral("isNoFolder"), isNo},
            {QStringLiteral("isCurrent"), (path == m_directory)},
            {QStringLiteral("sessionCount"), counts.value(path, 0)}
        });
    };

    // Stable order (recent list, as saved): the open folder is marked, not moved.
    addProject(noFolder);
    const QJsonObject s = Paths::loadSettings();
    for (const QJsonValue &v : s.value(QStringLiteral("recentProjects")).toArray())
        addProject(v.toString());
    if (!m_directory.isEmpty())
        addProject(m_directory);

    for (auto it = counts.begin(); it != counts.end(); ++it)
        addProject(it.key());

    return list;
}

void AppController::submit(const QString &rawText)
{
    const QString trimmed = rawText.trimmed();
    if (trimmed.isEmpty())
        return;
    if (busy() && !m_otoGonderim) {
        m_kuyruk << trimmed;
        Q_EMIT queueChanged();
        Q_EMIT toast(QCoreApplication::translate("Orbital", "Sıraya alındı (%1). Şu anki iş bitince gönderilecek.").arg(m_kuyruk.size()));
        return;
    }
    if (!m_otoGonderim)
        m_otoTekrar = 0;

    m_promptHistory.removeAll(trimmed);
    m_promptHistory.append(trimmed);
    while (m_promptHistory.size() > 100)
        m_promptHistory.removeFirst();
    savePromptHistory();
    Q_EMIT promptHistoryChanged();

    if (trimmed.startsWith(QLatin1Char('/'))) {
        const QString cmdLine = trimmed.mid(1);
        const int spaceIdx = cmdLine.indexOf(QLatin1Char(' '));
        const QString name = (spaceIdx >= 0 ? cmdLine.left(spaceIdx) : cmdLine).trimmed();
        const QString args = (spaceIdx >= 0 ? cmdLine.mid(spaceIdx + 1) : QString()).trimmed();

        if (m_skills->find(name)) {
            QStringList skills = m_attached;
            if (!skills.contains(name))
                skills << name;
            QString text = trimmed.mid(name.size() + 1).trimmed();
            if (text.isEmpty()) {
                attachSkill(name);
                return;
            }
            m_attached.clear();
            Q_EMIT attachedSkillsChanged();
            if (m_sessionId.isEmpty()) {
                m_chat->clear();
                m_engine->createSession([this, text, skills](const QString &id, const QString &error) {
                    if (id.isEmpty()) {
                        m_chat->addError(QCoreApplication::translate("Orbital", "Oturum oluşturulamadı: %1").arg(error));
                        return;
                    }
                    m_sessionId = id;
                    m_sessionTitle = text.simplified().left(60);
                    Q_EMIT sessionChanged();
                    dispatch(text, skills);
                    refreshSessions();
                });
                return;
            }
            dispatch(text, skills);
            return;
        }

        if (handleSlashCommand(name, args))
            return;
    }

    if (!m_engine || !m_engineReady) {
        m_queued = trimmed;
        Q_EMIT toast(QCoreApplication::translate("Orbital", "Motor hazırlanıyor; mesajın hazır olunca gönderilecek"));
        return;
    }

    if (isCurrentModelLocked()) {
        Q_EMIT toast(QCoreApplication::translate("Orbital", "Seçili modelin kotası dolmuş durumda (🔒). Farklı bir model seçebilir veya /kilit-ac yazabilirsiniz."));
    }

    QString text = trimmed;
    QStringList skills = m_attached;

    QString reason;
    if (!m_plugins->runBeforePrompt(&text, m_sessionId, m_directory, &reason)) {
        Q_EMIT toast(reason);
        return;
    }
    m_attached.clear();
    Q_EMIT attachedSkillsChanged();

    if (m_sessionId.isEmpty()) {
        m_chat->clear();
        m_engine->createSession([this, text, skills](const QString &id, const QString &error) {
            if (id.isEmpty()) {
                m_chat->addError(QCoreApplication::translate("Orbital", "Oturum oluşturulamadı: %1").arg(error));
                return;
            }
            m_sessionId = id;
            m_sessionTitle = text.simplified().left(60);
            Q_EMIT sessionChanged();
            dispatch(text, skills);
            refreshSessions();
        });
        return;
    }
    dispatch(text, skills);
}

void AppController::dispatch(const QString &text, const QStringList &skills)
{
    if (!m_otoGonderim)  // kota sonrası otomatik yeniden gönderimde mesaj sohbette zaten var
        m_chat->addUser(text, skills);
    setThinking(true);
    setBusyFor(m_sessionId, true); // before dispatching: a synchronous failure must be able to clear it
    Q_EMIT scrollToEnd();
    if (text.startsWith(QLatin1Char('/'))) {
        const QString name = text.mid(1).section(QLatin1Char(' '), 0, 0);
        m_engine->runCommand(m_sessionId, name, text.mid(name.size() + 1).trimmed(), modelRef(), m_agent);
    } else {
        m_engine->send(m_sessionId, text, skills, modelRef(), m_agent);
    }
}

void AppController::stop()
{
    if (m_engine && !m_sessionId.isEmpty() && busy())
        m_engine->abort(m_sessionId);
}

void AppController::attachSkill(const QString &name)
{
    if (m_attached.contains(name))
        return;
    m_attached << name;
    Q_EMIT attachedSkillsChanged();
}

void AppController::detachSkill(const QString &name)
{
    if (m_attached.removeAll(name))
        Q_EMIT attachedSkillsChanged();
}

void AppController::replyPermission(const QString &reply)
{
    if (m_permissionQueue.isEmpty())
        return;
    const PermissionRequest r = m_permissionQueue.takeFirst();
    if (m_engine)
        m_engine->replyPermission(r, reply);
    if (m_permissionQueue.isEmpty()) {
        m_permission.clear();
    } else {
        const PermissionRequest &n = m_permissionQueue.first();
        m_permission = QVariantMap{{QStringLiteral("tool"), n.title}, {QStringLiteral("detail"), n.detail}};
    }
    Q_EMIT permissionChanged();
}

void AppController::replyQuestion(const QVariantList &answers)
{
    if (m_questionQueue.isEmpty())
        return;
    const QuestionRequest r = m_questionQueue.takeFirst();
    QJsonArray answersArray;
    for (const QVariant &ans : answers) {
        if (ans.userType() == QMetaType::QVariantList || ans.canConvert<QVariantList>()) {
            QJsonArray sub;
            for (const QVariant &item : ans.toList()) {
                const QString s = item.toString().trimmed();
                if (!s.isEmpty())
                    sub.append(s);
            }
            answersArray.append(sub);
        } else {
            const QString s = ans.toString().trimmed();
            answersArray.append(s.isEmpty() ? QJsonArray{} : QJsonArray{s});
        }
    }
    if (m_engine)
        m_engine->replyQuestion(r.id, answersArray);

    if (m_questionQueue.isEmpty()) {
        m_question.clear();
    } else {
        const QuestionRequest &n = m_questionQueue.first();
        m_question = QVariantMap{{QStringLiteral("id"), n.id},
                                 {QStringLiteral("sessionId"), n.sessionId},
                                 {QStringLiteral("questions"), n.questions.toVariantList()}};
    }
    Q_EMIT questionChanged();
}

void AppController::rejectQuestion()
{
    if (m_questionQueue.isEmpty())
        return;
    const QuestionRequest r = m_questionQueue.takeFirst();
    if (m_engine)
        m_engine->rejectQuestion(r.id);

    if (m_questionQueue.isEmpty()) {
        m_question.clear();
    } else {
        const QuestionRequest &n = m_questionQueue.first();
        m_question = QVariantMap{{QStringLiteral("id"), n.id},
                                 {QStringLiteral("sessionId"), n.sessionId},
                                 {QStringLiteral("questions"), n.questions.toVariantList()}};
    }
    Q_EMIT questionChanged();
}


void AppController::runAction(int index)
{
    const QList<PluginAction> list = m_plugins->actions();
    if (index < 0 || index >= list.size())
        return;
    const PluginAction action = list.at(index);
    auto *proc = new QProcess(this);
    proc->setWorkingDirectory(m_directory);
    proc->setProcessChannelMode(QProcess::MergedChannels);
    connect(proc, &QProcess::finished, this, [this, proc, action] {
        proc->deleteLater();
        const QString out = QString::fromUtf8(proc->readAll()).trimmed();
        submit(QStringLiteral("```\n$ %1\n%2\n```").arg(action.run, out.left(20000)));
    });
    const Platform::Command sh = Platform::shell(action.run);
    proc->start(sh.program, sh.arguments);
}

void AppController::copyText(const QString &text)
{
    QGuiApplication::clipboard()->setText(text);
    Q_EMIT toast(QCoreApplication::translate("Orbital", "Panoya kopyalandı"));
}

void AppController::openLink(const QString &link)
{
    QUrl url = QUrl::fromUserInput(link);
    const QString scheme = url.scheme().toLower();
    if (scheme != QLatin1String("http") && scheme != QLatin1String("https") && scheme != QLatin1String("mailto")) {
        Q_EMIT toast(QCoreApplication::translate("Orbital", "Bu bağlantı türü açılamaz: %1").arg(link.left(80)));
        return;
    }
    if (qEnvironmentVariableIsSet("ORBITAL_SCREENSHOT")) { // test runs: don't launch a browser
        qInfo("openLink: %s", qPrintable(url.toString()));
        return;
    }
    QDesktopServices::openUrl(url);
}

QString AppController::linkifyPlain(const QString &text) const
{
    static const QRegularExpression url(QStringLiteral("((?:https?://|www\\.)[^\\s<>\"']*[^\\s<>\"'.,;:!?)\\]])"),
                                        QRegularExpression::CaseInsensitiveOption);
    QString html;
    qsizetype last = 0;
    auto it = url.globalMatch(text);
    while (it.hasNext()) {
        const auto m = it.next();
        html += text.mid(last, m.capturedStart() - last).toHtmlEscaped();
        const QString shown = m.captured(1);
        const QString target = shown.startsWith(QStringLiteral("www."), Qt::CaseInsensitive) ? QStringLiteral("https://") + shown : shown;
        html += QStringLiteral("<a href=\"%1\">%2</a>").arg(target.toHtmlEscaped(), shown.toHtmlEscaped());
        last = m.capturedEnd();
    }
    html += text.mid(last).toHtmlEscaped();
    html.replace(QLatin1Char('\n'), QStringLiteral("<br>"));
    return html;
}

bool AppController::autoMode() const
{
    return !m_plugins->autoModePlugin().isEmpty();
}

void AppController::disableAutoMode()
{
    const QString id = m_plugins->autoModePlugin();
    if (id.isEmpty())
        return;
    setPluginEnabled(id, false);
    applySettings();
    Q_EMIT toast(QCoreApplication::translate("Orbital", "Oto-mod kapatıldı; Orbital riskli adımlardan önce yine izin isteyecek"));
}

void AppController::openPath(const QString &path)
{
    QDesktopServices::openUrl(QUrl::fromLocalFile(path));
}

void AppController::loadPromptHistory()
{
    QFile f(Paths::dataDir() + QStringLiteral("/prompt_history.json"));
    if (f.open(QIODevice::ReadOnly)) {
        const QJsonArray arr = QJsonDocument::fromJson(f.readAll()).array();
        for (const QJsonValue &v : arr) {
            const QString s = v.toString();
            if (!s.isEmpty())
                m_promptHistory.append(s);
        }
    }
}

void AppController::savePromptHistory()
{
    QFile f(Paths::dataDir() + QStringLiteral("/prompt_history.json"));
    if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        QJsonArray arr;
        for (const QString &s : m_promptHistory)
            arr.append(s);
        f.write(QJsonDocument(arr).toJson(QJsonDocument::Compact));
    }
}

void AppController::clearPromptHistory()
{
    m_promptHistory.clear();
    savePromptHistory();
    Q_EMIT promptHistoryChanged();
}

void AppController::toggleAutoMode()
{
    if (autoMode()) {
        disableAutoMode();
    } else {
        setPluginEnabled(QStringLiteral("oto-mod"), true);
        applySettings();
        Q_EMIT toast(QCoreApplication::translate("Orbital", "Oto-mod açıldı ⚡; Orbital artık izin istemeden çalışacak"));
    }
}

// How long a limit error locks a model: the provider's own hint when it gives one
// ("retry after 30 seconds", "try again in 1m20.5s", retryDelay "45s"), otherwise a guess by kind.
static qint64 lockDurationMs(const QString &message)
{
    const QString l = message.toLower();
    qint64 ms = 0;
    static const QRegularExpression after(QStringLiteral("retry[ _-]?after\\D{0,4}(\\d+(?:\\.\\d+)?)"));
    static const QRegularExpression tryIn(QStringLiteral("(?:try again in|retry in|retry ?delay\\W*)\\s*((?:\\d+(?:\\.\\d+)?\\s*(?:ms|h|m|s)\\s*)+)"));
    static const QRegularExpression part(QStringLiteral("(\\d+(?:\\.\\d+)?)\\s*(ms|h|m|s)"));
    if (const auto m = after.match(l); m.hasMatch()) {
        ms = qint64(m.captured(1).toDouble() * 1000);
    } else if (const auto m = tryIn.match(l); m.hasMatch()) {
        for (auto it = part.globalMatch(m.captured(1)); it.hasNext();) {
            const auto p = it.next();
            const double v = p.captured(1).toDouble();
            const QString unit = p.captured(2);
            ms += qint64(unit == QLatin1String("h") ? v * 3600000 : unit == QLatin1String("m") ? v * 60000
                         : unit == QLatin1String("s") ? v * 1000 : v);
        }
    }
    if (ms > 0)
        return qBound(qint64(30 * 1000), ms + 1000, qint64(24 * 3600 * 1000));
    if (l.contains(QStringLiteral("credit balance")) || l.contains(QStringLiteral("billing"))
        || l.contains(QStringLiteral("insufficient_quota")) || l.contains(QStringLiteral("exceeded your current quota"))
        || l.contains(QStringLiteral("no longer available")))
        return 6 * 3600 * 1000;
    if (l.contains(QStringLiteral("quota")) || l.contains(QStringLiteral("usage limit")) || l.contains(QStringLiteral("free usage"))
        || l.contains(QStringLiteral("limit reached")) || l.contains(QStringLiteral("resourceexhausted")))
        return 3600 * 1000;
    return 5 * 60 * 1000; // rate limits and overload clear up quickly
}

QString AppController::lockText(const QString &ref) const
{
    const qint64 until = m_lockedModels.value(ref);
    if (!until)
        return {};
    const QDateTime at = QDateTime::fromMSecsSinceEpoch(until);
    return at.date() == QDate::currentDate() ? at.toString(QStringLiteral("HH:mm"))
                                             : at.toString(QStringLiteral("d.MM HH:mm"));
}

void AppController::loadLockedModels()
{
    m_lockedModels.clear();
    // {ref: unlock time in ms}; the old list format (locks that never expired) is dropped.
    const QJsonObject locks = Paths::loadSettings().value(QStringLiteral("lockedModels")).toObject();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (auto it = locks.begin(); it != locks.end(); ++it) {
        const qint64 until = qint64(it.value().toDouble());
        if (until > now)
            m_lockedModels.insert(it.key(), until);
    }
}

void AppController::saveLockedModels()
{
    QJsonObject s = Paths::loadSettings();
    QJsonObject locks;
    for (auto it = m_lockedModels.cbegin(); it != m_lockedModels.cend(); ++it)
        locks.insert(it.key(), double(it.value()));
    s.insert(QStringLiteral("lockedModels"), locks);
    Paths::saveSettings(s);
}

void AppController::syncLockFlags()
{
    for (int i = 0; i < m_models.size(); ++i) {
        QVariantMap m = m_models.at(i).toMap();
        const QString r = m.value(QStringLiteral("ref")).toString();
        m.insert(QStringLiteral("locked"), m_lockedModels.contains(r));
        m.insert(QStringLiteral("lockText"), lockText(r));
        m_models[i] = m;
    }
    saveLockedModels();
    Q_EMIT modelsChanged();
    Q_EMIT modelChanged();
}

void AppController::expireLocks()
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QStringList freed;
    for (auto it = m_lockedModels.begin(); it != m_lockedModels.end();) {
        if (it.value() <= now) {
            freed << it.key();
            it = m_lockedModels.erase(it);
        } else {
            ++it;
        }
    }
    if (freed.isEmpty())
        return;
    syncLockFlags();
    Q_EMIT toast(freed.size() == 1
                     ? QCoreApplication::translate("Orbital", "🔓 %1 modelinin limiti sıfırlandı, tekrar kullanılabilir.")
                           .arg(prettyModelName(freed.first().section(QLatin1Char('/'), 1), nullptr))
                     : QCoreApplication::translate("Orbital", "🔓 %1 modelin limiti sıfırlandı.").arg(freed.size()));
}

// First usable model after a lock: free OpenCode models, then cheap fast models, then anything unlocked.
QString AppController::fallbackModel() const
{
    // Kota dolunca sıra: opencode'un diğer ücretsiz modelleri -> Gemini -> kalan her şey.
    auto acik = [this](const QString &r) { return !r.isEmpty() && !m_lockedModels.contains(r); };
    QStringList refs;
    for (const QVariant &v : m_models)
        refs << v.toMap().value(QStringLiteral("ref")).toString();

    static const QStringList kOncelikli{QStringLiteral("opencode/deepseek-v4.1-flash-free"), QStringLiteral("opencode/big-pickle")};
    for (const QString &r : kOncelikli)
        if (refs.contains(r) && acik(r))
            return r;
    for (const QVariant &v : m_models) {
        const QVariantMap m = v.toMap();
        const QString r = m.value(QStringLiteral("ref")).toString();
        if (r.startsWith(QLatin1String("opencode/")) && m.value(QStringLiteral("free")).toBool() && acik(r))
            return r;
    }
    static const QStringList kGemini{QStringLiteral("gemini/gemini-3.5-flash"), QStringLiteral("gemini/gemini-3.5-flash-lite"),
                                     QStringLiteral("gemini/gemini-3-flash-preview"), QStringLiteral("gemini/gemini-3.1-flash-lite")};
    for (const QString &r : kGemini)
        if (refs.contains(r) && acik(r))
            return r;
    for (const QString &r : std::as_const(refs))
        if (acik(r))
            return r;
    return {};
}

void AppController::lockModel(const QString &ref, const QString &reason)
{
    if (ref.isEmpty())
        return;
    const QString low = reason.toLower();
    const QString providerPrefix = ref.section(QLatin1Char('/'), 0, 0) + QLatin1Char('/');
    // Account-wide limits lock every model of that provider.
    const bool lockAllProvider = (providerPrefix == QLatin1String("opencode/")
                                  && (low.contains(QStringLiteral("free usage exceeded"))
                                      || low.contains(QStringLiteral("free limit reached"))
                                      || low.contains(QStringLiteral("free usage limit reached"))))
                              || (providerPrefix == QLatin1String("anthropic/")
                                  && low.contains(QStringLiteral("credit balance is too low")));
    const qint64 until = QDateTime::currentMSecsSinceEpoch() + lockDurationMs(reason);

    m_lockedModels.insert(ref, until);
    if (lockAllProvider) {
        for (const QVariant &v : std::as_const(m_models)) {
            const QString r = v.toMap().value(QStringLiteral("ref")).toString();
            if (r.startsWith(providerPrefix))
                m_lockedModels.insert(r, until);
        }
    }
    syncLockFlags();

    const QString name = prettyModelName(ref.section(QLatin1Char('/'), 1), nullptr);
    const QString shown = name.isEmpty() ? ref : name;
    if (m_lockedModels.contains(m_modelRef)) {
        const QString fallback = fallbackModel();
        if (!fallback.isEmpty() && fallback != m_modelRef) {
            QString fallbackName;
            for (const QVariant &v : std::as_const(m_models))
                if (v.toMap().value(QStringLiteral("ref")).toString() == fallback)
                    fallbackName = v.toMap().value(QStringLiteral("name")).toString();
            setModel(fallback);
            Q_EMIT toast(QCoreApplication::translate("Orbital", "Model limiti doldu (🔒 %1'e kadar): %2 → %3 modeline geçildi.")
                             .arg(lockText(ref), shown, fallbackName.isEmpty() ? fallback : fallbackName));
            return;
        }
    }
    Q_EMIT toast(QCoreApplication::translate("Orbital", "Model limiti doldu (🔒): %1, %2'de kendiliğinden açılır.").arg(shown, lockText(ref)));
}

void AppController::unlockModel(const QString &ref)
{
    if (m_lockedModels.remove(ref))
        syncLockFlags();
}

void AppController::unlockProvider(const QString &prefix)
{
    bool changed = false;
    for (auto it = m_lockedModels.begin(); it != m_lockedModels.end();) {
        if (it.key().startsWith(prefix)) {
            it = m_lockedModels.erase(it);
            changed = true;
        } else {
            ++it;
        }
    }
    if (changed)
        syncLockFlags();
}

void AppController::unlockAllModels()
{
    m_lockedModels.clear();
    syncLockFlags();
}

// ---------------------------------------------------------------- sites.oedge.xyz'ye yayın

namespace {

QString webBaseUrl()
{
    return qEnvironmentVariable("ORBITAL_WEB_URL", QStringLiteral("https://yz.oedge.xyz"));
}

bool isLocalRef(const QString &ref)
{
    const QString r = ref.trimmed();
    return !r.isEmpty() && !r.startsWith(QLatin1Char('#')) && !r.contains(QLatin1String("://"))
           && !r.startsWith(QLatin1String("//")) && !r.startsWith(QLatin1String("data:"))
           && !r.startsWith(QLatin1String("mailto:")) && !r.startsWith(QLatin1String("javascript:"));
}

// Göreli yolu base'e göre çözer; proje kökünün dışına çıkmaya izin vermez.
QString resolveLocal(const QDir &base, const QString &root, const QString &ref)
{
    QString clean = ref.trimmed();
    clean = clean.section(QLatin1Char('?'), 0, 0).section(QLatin1Char('#'), 0, 0);
    clean = QUrl::fromPercentEncoding(clean.toUtf8());
    const QString path = QDir::cleanPath(clean.startsWith(QLatin1Char('/')) ? root + clean : base.absoluteFilePath(clean));
    if (!path.startsWith(QDir::cleanPath(root) + QLatin1Char('/')) || !QFileInfo(path).isFile())
        return {};
    return path;
}

QString mimeFor(const QString &path)
{
    static const QHash<QString, QString> m{
        {QStringLiteral("png"), QStringLiteral("image/png")},   {QStringLiteral("jpg"), QStringLiteral("image/jpeg")},
        {QStringLiteral("jpeg"), QStringLiteral("image/jpeg")}, {QStringLiteral("gif"), QStringLiteral("image/gif")},
        {QStringLiteral("svg"), QStringLiteral("image/svg+xml")}, {QStringLiteral("webp"), QStringLiteral("image/webp")},
        {QStringLiteral("avif"), QStringLiteral("image/avif")}, {QStringLiteral("ico"), QStringLiteral("image/x-icon")},
        {QStringLiteral("woff"), QStringLiteral("font/woff")},  {QStringLiteral("woff2"), QStringLiteral("font/woff2")},
        {QStringLiteral("ttf"), QStringLiteral("font/ttf")},    {QStringLiteral("otf"), QStringLiteral("font/otf")},
        {QStringLiteral("mp3"), QStringLiteral("audio/mpeg")},  {QStringLiteral("mp4"), QStringLiteral("video/mp4")},
    };
    return m.value(QFileInfo(path).suffix().toLower());
}

// 2 MB'a kadar görsel/yazı tipini data: adresine çevirir; büyük ya da bilinmeyen dosya için boş döner.
QString dataUri(const QString &path)
{
    const QString mime = mimeFor(path);
    QFile f(path);
    if (mime.isEmpty() || f.size() > 2 * 1024 * 1024 || !f.open(QIODevice::ReadOnly))
        return {};
    return QStringLiteral("data:%1;base64,%2").arg(mime, QString::fromLatin1(f.readAll().toBase64()));
}

// CSS içindeki url(...) başvurularını gömer.
QString inlineCssUrls(const QString &css, const QDir &base, const QString &root)
{
    static const QRegularExpression urlRe(QStringLiteral("url\\(\\s*(['\"]?)([^'\")]+)\\1\\s*\\)"));
    QString out;
    qsizetype last = 0;
    auto it = urlRe.globalMatch(css);
    while (it.hasNext()) {
        const auto m = it.next();
        out += css.mid(last, m.capturedStart() - last);
        const QString ref = m.captured(2);
        const QString path = isLocalRef(ref) ? resolveLocal(base, root, ref) : QString();
        const QString uri = path.isEmpty() ? QString() : dataUri(path);
        out += uri.isEmpty() ? m.captured(0) : QStringLiteral("url(\"%1\")").arg(uri);
        last = m.capturedEnd();
    }
    return out + css.mid(last);
}

QString readText(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
}

} // namespace

// Kod: projenin sayfasını tek bir HTML'de toplar (sites.oedge.xyz tek index.html barındırır).
QString AppController::projectSiteHtml(const QString &arg, QString *title, QString *error) const
{
    const QString root = QDir::cleanPath(m_directory);
    QString file;
    if (!arg.isEmpty()) {
        file = resolveLocal(QDir(root), root, arg);
        if (file.isEmpty()) {
            *error = QCoreApplication::translate("Orbital", "`%1` projede bulunamadı.").arg(arg);
            return {};
        }
    } else {
        for (const QString &c : {QStringLiteral("index.html"), QStringLiteral("dist/index.html"), QStringLiteral("build/index.html"),
                                 QStringLiteral("public/index.html"), QStringLiteral("out/index.html"), QStringLiteral("site/index.html"),
                                 QStringLiteral("docs/index.html")}) {
            if (QFileInfo(root + QLatin1Char('/') + c).isFile()) {
                file = root + QLatin1Char('/') + c;
                break;
            }
        }
        if (file.isEmpty()) {
            *error = QCoreApplication::translate("Orbital", "Projede `index.html` yok. Yayınlanacak dosyayı yaz: `/yayinla sayfa.html`");
            return {};
        }
    }
    if (QFileInfo(file).size() > 8 * 1024 * 1024) {
        *error = QCoreApplication::translate("Orbital", "`%1` çok büyük (8 MB sınırı).").arg(QDir(root).relativeFilePath(file));
        return {};
    }
    const QDir base = QFileInfo(file).absoluteDir();
    QString html = readText(file);

    // <link rel="stylesheet" href="yerel.css"> -> <style>…</style>
    static const QRegularExpression linkRe(QStringLiteral("<link\\b[^>]*>"), QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression hrefRe(QStringLiteral("href\\s*=\\s*(['\"])([^'\"]+)\\1"), QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression relRe(QStringLiteral("rel\\s*=\\s*(['\"]?)([^'\" >]+)"), QRegularExpression::CaseInsensitiveOption);
    QString out;
    qsizetype last = 0;
    auto it = linkRe.globalMatch(html);
    while (it.hasNext()) {
        const auto m = it.next();
        out += html.mid(last, m.capturedStart() - last);
        last = m.capturedEnd();
        const QString tag = m.captured(0);
        const QString href = hrefRe.match(tag).captured(2);
        const QString rel = relRe.match(tag).captured(2).toLower();
        const QString path = isLocalRef(href) ? resolveLocal(base, root, href) : QString();
        if (!path.isEmpty() && rel == QLatin1String("stylesheet")) {
            out += QStringLiteral("<style>\n%1\n</style>").arg(inlineCssUrls(readText(path), QFileInfo(path).absoluteDir(), root));
        } else if (!path.isEmpty() && rel.contains(QLatin1String("icon"))) {
            const QString uri = dataUri(path);
            out += uri.isEmpty() ? tag : QString(tag).replace(href, uri);
        } else {
            out += tag;
        }
    }
    html = out + html.mid(last);

    // <script src="yerel.js"></script> -> <script>…</script>
    static const QRegularExpression scriptRe(QStringLiteral("<script\\b([^>]*?)\\ssrc\\s*=\\s*(['\"])([^'\"]+)\\2([^>]*)>\\s*</script>"),
                                             QRegularExpression::CaseInsensitiveOption);
    out.clear();
    last = 0;
    it = scriptRe.globalMatch(html);
    while (it.hasNext()) {
        const auto m = it.next();
        out += html.mid(last, m.capturedStart() - last);
        last = m.capturedEnd();
        const QString src = m.captured(3);
        const QString path = isLocalRef(src) ? resolveLocal(base, root, src) : QString();
        if (path.isEmpty()) {
            out += m.captured(0);
            continue;
        }
        QString js = readText(path);
        js.replace(QLatin1String("</script"), QLatin1String("<\\/script"), Qt::CaseInsensitive);
        out += QStringLiteral("<script%1%2>\n%3\n</script>").arg(m.captured(1), m.captured(4), js);
    }
    html = out + html.mid(last);

    // <img src="yerel.png">, <source src=…>, poster=… -> data: adresi; satır içi style="…url()…" de
    static const QRegularExpression attrRe(QStringLiteral("\\b(src|poster)\\s*=\\s*(['\"])([^'\"]+)\\2"),
                                           QRegularExpression::CaseInsensitiveOption);
    out.clear();
    last = 0;
    it = attrRe.globalMatch(html);
    while (it.hasNext()) {
        const auto m = it.next();
        out += html.mid(last, m.capturedStart() - last);
        last = m.capturedEnd();
        const QString ref = m.captured(3);
        const QString path = isLocalRef(ref) ? resolveLocal(base, root, ref) : QString();
        const QString uri = path.isEmpty() ? QString() : dataUri(path);
        out += uri.isEmpty() ? m.captured(0) : QStringLiteral("%1=\"%2\"").arg(m.captured(1), uri);
    }
    html = inlineCssUrls(out + html.mid(last), base, root);

    static const QRegularExpression titleRe(QStringLiteral("<title[^>]*>([^<]*)</title>"), QRegularExpression::CaseInsensitiveOption);
    *title = titleRe.match(html).captured(1).trimmed();
    if (title->isEmpty())
        *title = QFileInfo(root).fileName();
    return html;
}

void AppController::publishSite(const QString &htmlIn, const QString &titleIn)
{
    if (m_publishing)
        return;
    const QString token = EdgeAccount::token();
    if (token.isEmpty()) {
        m_chat->setText(QStringLiteral("cmd_") + QString::number(QDateTime::currentMSecsSinceEpoch()),
                        QCoreApplication::translate("Orbital", "Site yayınlamak için önce **EdgeAccount ile giriş yap** (sol alttaki hesap düğmesi)."));
        Q_EMIT scrollToEnd();
        return;
    }

    QString html = htmlIn.trimmed(), title = titleIn.trimmed(), error;
    if (html.isEmpty()) {
        if (isNoFolder()) {
            html = m_chat->lastHtmlBlock();
            if (html.isEmpty())
                error = QCoreApplication::translate("Orbital", "Bu sohbette yayınlanacak bir HTML sayfası yok. Önce ORBITAL'a bir sayfa yazdır "
                                       "(örn. *\"kahve dükkânım için tek sayfalık site yap\"*), sonra `/yayinla` yaz.");
        } else {
            html = projectSiteHtml(QString(), &title, &error);
        }
    }
    if (html.isEmpty()) {
        m_chat->setText(QStringLiteral("cmd_") + QString::number(QDateTime::currentMSecsSinceEpoch()), error);
        Q_EMIT scrollToEnd();
        return;
    }
    if (html.size() > 20 * 1024 * 1024) {
        Q_EMIT toast(QCoreApplication::translate("Orbital", "Sayfa 20 MB'tan büyük; yayınlanamadı."));
        return;
    }
    if (title.isEmpty()) {
        static const QRegularExpression titleRe(QStringLiteral("<title[^>]*>([^<]*)</title>"), QRegularExpression::CaseInsensitiveOption);
        title = titleRe.match(html).captured(1).trimmed();
    }

    m_publishing = true;
    Q_EMIT publishingChanged();
    Q_EMIT toast(QCoreApplication::translate("Orbital", "Yayınlanıyor…"));
    QNetworkRequest req(QUrl(webBaseUrl() + QStringLiteral("/api/publish-site")));
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    req.setRawHeader("Authorization", "Bearer " + token.toUtf8());
    req.setTransferTimeout(60000);
    QNetworkReply *reply = m_nam->post(req, QJsonDocument(QJsonObject{{QStringLiteral("code"), html},
                                                                      {QStringLiteral("title"), title.left(120)}})
                                                 .toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        m_publishing = false;
        Q_EMIT publishingChanged();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QJsonObject o = QJsonDocument::fromJson(reply->readAll()).object();
        const QString key = QStringLiteral("cmd_") + QString::number(QDateTime::currentMSecsSinceEpoch());
        if (status == 200 && o.value(QStringLiteral("success")).toBool()) {
            const QString url = o.value(QStringLiteral("url")).toString();
            copyText(url);
            m_chat->setText(key, QCoreApplication::translate("Orbital", "### 🌐 Site yayında\n\n**[%1](%1)**\n\n"
                                                "Adres panoya kopyalandı. Her yayın yeni bir numara alır; "
                                                "değişiklikten sonra `/yayinla` ile yeniden yayınlayabilirsin.")
                                     .arg(url));
            Q_EMIT toast(QCoreApplication::translate("Orbital", "Yayınlandı: %1").arg(url));
        } else {
            QString msg = o.value(QStringLiteral("error")).toString();
            if (status == 401)
                msg = QCoreApplication::translate("Orbital", "Oturumun geçersiz; EdgeAccount ile yeniden giriş yap.");
            else if (msg.isEmpty())
                msg = reply->errorString();
            m_chat->setText(key, QCoreApplication::translate("Orbital", "Yayınlanamadı: %1").arg(msg));
            Q_EMIT toast(QCoreApplication::translate("Orbital", "Yayınlanamadı"));
        }
        Q_EMIT scrollToEnd();
    });
}

bool AppController::handleSlashCommand(const QString &name, const QString &args)
{
    const QString cmd = name.toLower();

    // /yayinla, /publish: sites.oedge.xyz'ye yayınla
    if (cmd == QLatin1String("yayinla") || cmd == QStringLiteral("yayınla") || cmd == QLatin1String("publish")) {
        m_chat->addUser(QStringLiteral("/") + name + (args.isEmpty() ? QString() : QLatin1Char(' ') + args), {});
        Q_EMIT scrollToEnd();
        if (!isNoFolder() && !args.isEmpty()) {
            QString title, error;
            const QString html = projectSiteHtml(args, &title, &error);
            if (html.isEmpty()) {
                m_chat->setText(QStringLiteral("cmd_") + QString::number(QDateTime::currentMSecsSinceEpoch()), error);
                return true;
            }
            publishSite(html, title);
        } else {
            publishSite();
        }
        return true;
    }

    // 1. /yardim, /help
    if (cmd == QLatin1String("yardim") || cmd == QLatin1String("help")) {
        m_chat->addUser(QStringLiteral("/") + name + (args.isEmpty() ? QString() : QLatin1Char(' ') + args), {});
        QString help = QCoreApplication::translate("Orbital", "### ⚡ Orbital Slash Komutları\n\n"
            "Aşağıdaki komutları doğrudan sohbet kutusuna yazarak kullanabilirsiniz:\n\n"
            "| Komut | Açıklama |\n"
            "| :--- | :--- |\n"
            "| `/yardim`, `/help` | Tüm kullanılabilir / komutlarını listeler |\n"
            "| `/yayinla`, `/publish [dosya]` | Siteyi **sites.oedge.xyz** adresinde yayınlar (Kod: projenin `index.html` dosyası, yerel CSS/JS/görseller gömülür; Sohbet: son HTML yanıtı) |\n"
            "| `/temizle`, `/clear` | Sohbeti temizler ve yeni bir oturum başlatır |\n"
            "| `/model [isim]` | Aktif modeli gösterir veya hızlıca değiştirir (Örn: `/model deepseek`) |\n"
            "| `/models` | Tüm modelleri, ücretsiz (✨) ve kilit (🔒) durumlarını listeler |\n"
            "| `/kilit-ac`, `/unlock [model/hepsi]` | Kotası dolup kilitlenen modellerin kilidini kaldırır |\n"
            "| `/durum`, `/status` | Çalışma alanı, model, mod ve token durumunu özetler |\n"
            "| `/oto`, `/auto` | İzin sormadan işlem yapma (Oto-mod) durumunu açar/kapatır |\n"
            "| `/mod`, `/agent [build/plan]` | Çalışma modunu değiştirir (Build: kod yazar, Plan: analiz) |\n"
            "| `/kaydet`, `/export` | Mevcut sohbeti Markdown (.md) olarak projeye kaydeder |\n"
            "| `/ozet`, `/compact` | Sohbeti özetleyerek bağlam boyutunu küçültür |\n"
            "| `/incele`, `/review` | Git diff değişikliklerini inceler ve hata/risk raporlar |\n"
            "| `/duzelt`, `/fix [hata]` | Belirtilen hatayı veya kodu adım adım analiz edip onarır |\n"
            "| `/commit [mesaj]` | Git değişikliklerine göre Conventional Commit önerir |\n"
            "| `/test [dosya]` | Belirtilen kod için birim testleri (unit tests) yazar |\n"
            "| `/dokuman`, `/docs [dosya]` | Kod için kapsamlı dokümantasyon üretir |\n\n"
            "💡 *Ayrıca `/limitsiz` veya `/figma-mcp` gibi yüklü skillerin adını yazarak o skilli iliştirebilirsiniz.*");
        m_chat->setText(QStringLiteral("cmd_") + QString::number(QDateTime::currentMSecsSinceEpoch()), help);
        Q_EMIT scrollToEnd();
        return true;
    }

    // 2. /temizle, /clear
    if (cmd == QLatin1String("temizle") || cmd == QLatin1String("clear")) {
        newChat();
        Q_EMIT toast(QCoreApplication::translate("Orbital", "Sohbet geçmişi temizlendi"));
        return true;
    }

    // 3. /model
    if (cmd == QLatin1String("model")) {
        if (args.isEmpty()) {
            m_chat->addUser(QStringLiteral("/model"), {});
            const QString status = isCurrentModelLocked() ? QCoreApplication::translate("Orbital", "🔒 Limit/Kota Doldu") : QCoreApplication::translate("Orbital", "Aktif");
            const QString reply = QCoreApplication::translate("Orbital", "### 🤖 Aktif Model Bilgisi\n"
                                                 "- **Model:** %1\n"
                                                 "- **Referans:** `%2`\n"
                                                 "- **Durum:** %3\n\n"
                                                 "Modeli değiştirmek için `/model <isim>` veya tüm modelleri görmek için `/models` yazabilirsiniz.")
                                      .arg(modelLabel(), modelRef(), status);
            m_chat->setText(QStringLiteral("cmd_") + QString::number(QDateTime::currentMSecsSinceEpoch()), reply);
            Q_EMIT scrollToEnd();
            return true;
        }

        QString targetRef;
        QString targetName;
        bool targetLocked = false;
        const QString needle = args.toLower();
        for (const QVariant &v : std::as_const(m_models)) {
            const QVariantMap m = v.toMap();
            const QString name = m.value(QStringLiteral("name")).toString();
            const QString ref = m.value(QStringLiteral("ref")).toString();
            const QString model = m.value(QStringLiteral("model")).toString();
            if (name.toLower().contains(needle) || ref.toLower().contains(needle) || model.toLower().contains(needle)) {
                targetRef = ref;
                targetName = name;
                targetLocked = m.value(QStringLiteral("locked")).toBool();
                break;
            }
        }
        if (!targetRef.isEmpty()) {
            setModel(targetRef);
            m_chat->addUser(QStringLiteral("/model ") + args, {});
            QString reply = QCoreApplication::translate("Orbital", "✅ Aktif model **%1** (`%2`) olarak ayarlandı.").arg(targetName, targetRef);
            if (targetLocked) {
                reply += QCoreApplication::translate("Orbital", "\n\n⚠️ **Dikkat:** Bu modelin kotası dolmuş olarak işaretlenmiş (🔒). Kilidi açmak için `/kilit-ac %1` yazabilirsiniz.").arg(targetRef);
            }
            m_chat->setText(QStringLiteral("cmd_") + QString::number(QDateTime::currentMSecsSinceEpoch()), reply);
            Q_EMIT scrollToEnd();
            Q_EMIT toast(QCoreApplication::translate("Orbital", "Model '%1' olarak ayarlandı").arg(targetName));
        } else {
            m_chat->addUser(QStringLiteral("/model ") + args, {});
            m_chat->addError(QCoreApplication::translate("Orbital", "'%1' aramasına uygun model bulunamadı. Kullanılabilir modelleri görmek için /models yazın.").arg(args));
            Q_EMIT scrollToEnd();
        }
        return true;
    }

    // 4. /models
    if (cmd == QLatin1String("models")) {
        m_chat->addUser(QStringLiteral("/models"), {});
        QString out = QCoreApplication::translate("Orbital", "### 📋 Kullanılabilir Modeller\n\n");
        QString lastProvider;
        for (const QVariant &v : std::as_const(m_models)) {
            const QVariantMap m = v.toMap();
            const QString prov = m.value(QStringLiteral("provider")).toString();
            if (prov != lastProvider) {
                lastProvider = prov;
                out += QStringLiteral("\n#### %1\n").arg(prov);
            }
            const bool isCur = m.value(QStringLiteral("ref")).toString() == modelRef();
            const bool isLocked = m.value(QStringLiteral("locked")).toBool();
            const bool isFree = m.value(QStringLiteral("free")).toBool();
            out += QStringLiteral("- %1 **%2** (`%3`) %4 %5\n")
                       .arg(isCur ? QStringLiteral("👉") : QStringLiteral("•"),
                            m.value(QStringLiteral("name")).toString(),
                            m.value(QStringLiteral("ref")).toString(),
                            isFree ? QCoreApplication::translate("Orbital", "✨ *Ücretsiz*") : QString(),
                            isLocked ? QCoreApplication::translate("Orbital", "🔒 **[Limit Doldu]**") : QString());
        }
        out += QCoreApplication::translate("Orbital", "\n*Modeli seçmek için `/model <isim>` yazabilirsiniz.*");
        m_chat->setText(QStringLiteral("cmd_") + QString::number(QDateTime::currentMSecsSinceEpoch()), out);
        Q_EMIT scrollToEnd();
        return true;
    }

    // 5. /kilit-ac, /unlock
    if (cmd == QLatin1String("kilit-ac") || cmd == QLatin1String("unlock")) {
        m_chat->addUser(QStringLiteral("/") + name + (args.isEmpty() ? QString() : QLatin1Char(' ') + args), {});
        if (args.isEmpty() || args.compare(QLatin1String("hepsi"), Qt::CaseInsensitive) == 0 || args.compare(QLatin1String("all"), Qt::CaseInsensitive) == 0) {
            unlockAllModels();
            m_chat->setText(QStringLiteral("cmd_") + QString::number(QDateTime::currentMSecsSinceEpoch()),
                            QCoreApplication::translate("Orbital", "🔓 **Tüm modellerin kilitleri kaldırıldı.** Artık modelleri tekrar deneyebilirsiniz."));
            Q_EMIT toast(QCoreApplication::translate("Orbital", "Tüm model kilitleri açıldı"));
        } else {
            QString matchedRef;
            for (const QString &r : m_lockedModels.keys()) {
                if (r.contains(args, Qt::CaseInsensitive)) {
                    matchedRef = r;
                    break;
                }
            }
            if (matchedRef.isEmpty())
                matchedRef = args;
            unlockModel(matchedRef);
            m_chat->setText(QStringLiteral("cmd_") + QString::number(QDateTime::currentMSecsSinceEpoch()),
                            QCoreApplication::translate("Orbital", "🔓 **%1** modelinin kilidi kaldırıldı.").arg(matchedRef));
            Q_EMIT toast(QCoreApplication::translate("Orbital", "Model kilidi açıldı: %1").arg(matchedRef));
        }
        Q_EMIT scrollToEnd();
        return true;
    }

    // 6. /durum, /status
    if (cmd == QLatin1String("durum") || cmd == QLatin1String("status")) {
        m_chat->addUser(QStringLiteral("/") + name, {});
        QString lockedStr;
        if (m_lockedModels.isEmpty()) {
            lockedStr = QCoreApplication::translate("Orbital", "*Kilitli model yok*");
        } else {
            QStringList l;
            for (auto it = m_lockedModels.cbegin(); it != m_lockedModels.cend(); ++it)
                l << QCoreApplication::translate("Orbital", "`%1` 🔒 (%2'de açılır)").arg(it.key(), lockText(it.key()));
            lockedStr = l.join(QStringLiteral(", "));
        }
        QString statusText = QCoreApplication::translate("Orbital", "### 📊 Orbital Sistem Durumu\n\n"
            "- **Sürüm:** `v%14`\n"
            "- **Çalışma Alanı:** `%1` (%2)\n"
            "- **Aktif Motor:** `%3` (%4)\n"
            "- **Aktif Model:** **%5** (`%6`) %7\n"
            "- **Çalışma Modu:** `%8` (%9)\n"
            "- **Oto-Mod (İzin İstememe):** %10\n"
            "- **Kilitli Modeller:** %11\n"
            "- **Bağlı Skiller:** %12\n"
            "- **Token Kullanımı:** %13\n").arg(projectName(), projectPath(),
              engineId() == QLatin1String("opencode") ? QStringLiteral("ORBITAL") : QStringLiteral("Orbital Core"),
              engineReady() ? QCoreApplication::translate("Orbital", "Hazır") : QCoreApplication::translate("Orbital", "Başlatılıyor"),
              modelLabel(), modelRef(), isCurrentModelLocked() ? QCoreApplication::translate("Orbital", "🔒 **[Limit/Kota Doldu]**") : QCoreApplication::translate("Orbital", "✅ Normal"),
              m_agent == QLatin1String("build") ? QStringLiteral("Build") : QStringLiteral("Plan"),
              m_agent == QLatin1String("build") ? QCoreApplication::translate("Orbital", "Dosya yazar, komut çalıştırır") : QCoreApplication::translate("Orbital", "Yalnızca okur ve plan çıkarır"),
              autoMode() ? QCoreApplication::translate("Orbital", "⚡ **Açık** (İzin istemez)") : QCoreApplication::translate("Orbital", "Kapalı (Güvenli mod)"),
              lockedStr,
              m_attached.isEmpty() ? QCoreApplication::translate("Orbital", "*Yok*") : m_attached.join(QStringLiteral(", ")),
              m_usage.isEmpty() ? QCoreApplication::translate("Orbital", "0 token") : m_usage)
            .arg(appVersion());

        m_chat->setText(QStringLiteral("cmd_") + QString::number(QDateTime::currentMSecsSinceEpoch()), statusText);
        Q_EMIT scrollToEnd();
        return true;
    }

    // 7. /oto, /auto
    if (cmd == QLatin1String("oto") || cmd == QLatin1String("auto")) {
        toggleAutoMode();
        m_chat->addUser(QStringLiteral("/") + name, {});
        const QString msg = autoMode()
            ? QCoreApplication::translate("Orbital", "⚡ **Oto-mod açıldı.** Orbital artık komut çalıştırma ve dosya düzenleme işlemleri için onay sormadan ilerleyecektir.")
            : QCoreApplication::translate("Orbital", "🛡️ **Oto-mod kapatıldı.** Orbital kritik dosya ve komut işlemlerinden önce onay isteyecektir.");
        m_chat->setText(QStringLiteral("cmd_") + QString::number(QDateTime::currentMSecsSinceEpoch()), msg);
        Q_EMIT scrollToEnd();
        return true;
    }

    // 8. /mod, /agent
    if (cmd == QLatin1String("mod") || cmd == QLatin1String("agent")) {
        m_chat->addUser(QStringLiteral("/") + name + (args.isEmpty() ? QString() : QLatin1Char(' ') + args), {});
        if (args.compare(QLatin1String("plan"), Qt::CaseInsensitive) == 0) {
            setAgent(QStringLiteral("plan"));
            m_chat->setText(QStringLiteral("cmd_") + QString::number(QDateTime::currentMSecsSinceEpoch()),
                            QCoreApplication::translate("Orbital", "🔍 Çalışma modu **Plan** olarak ayarlandı. Orbital yalnızca okuma yapıp plan hazırlayacak."));
        } else if (args.compare(QLatin1String("build"), Qt::CaseInsensitive) == 0) {
            setAgent(QStringLiteral("build"));
            m_chat->setText(QStringLiteral("cmd_") + QString::number(QDateTime::currentMSecsSinceEpoch()),
                            QCoreApplication::translate("Orbital", "🔨 Çalışma modu **Build** olarak ayarlandı. Orbital dosyaları düzenleyebilir ve komutları çalıştırabilir."));
        } else {
            m_chat->setText(QStringLiteral("cmd_") + QString::number(QDateTime::currentMSecsSinceEpoch()),
                            QCoreApplication::translate("Orbital", "Kullanım: `/mod build` veya `/mod plan`. (Şu anki mod: **%1**)").arg(m_agent));
        }
        Q_EMIT scrollToEnd();
        return true;
    }

    // 9. /kaydet, /export
    if (cmd == QLatin1String("kaydet") || cmd == QLatin1String("export")) {
        m_chat->addUser(QStringLiteral("/") + name, {});
        const QString exportDir = (m_directory == Paths::noFolderDir() || m_directory.isEmpty())
                                      ? QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation)
                                      : m_directory;
        const QString filename = QStringLiteral("orbital-sohbet-%1.md").arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-hhmmss")));
        const QString fullPath = exportDir + QLatin1Char('/') + filename;
        QFile f(fullPath);
        if (f.open(QIODevice::WriteOnly | QIODevice::Text)) {
            f.write(m_chat->exportMarkdown(m_sessionTitle, projectName()).toUtf8());
            f.close();
            m_chat->setText(QStringLiteral("cmd_") + QString::number(QDateTime::currentMSecsSinceEpoch()),
                            QCoreApplication::translate("Orbital", "💾 **Sohbet başarıyla kaydedildi:**\n`%1`").arg(fullPath));
            Q_EMIT toast(QCoreApplication::translate("Orbital", "Sohbet kaydedildi: %1").arg(filename));
        } else {
            m_chat->addError(QCoreApplication::translate("Orbital", "Dosya kaydedilemedi: %1").arg(f.errorString()));
        }
        Q_EMIT scrollToEnd();
        return true;
    }

    // AI-Assisted Prompt Commands
    // 10. /ozet, /compact
    if (cmd == QLatin1String("ozet") || cmd == QLatin1String("compact")) {
        const QString prompt = QCoreApplication::translate("Orbital", "Lütfen şu ana kadarki sohbetimizin ana hatlarını, alınan teknik kararları, "
                                              "yapılan değişiklikleri ve sıradaki adımları net, maddeler halinde ve kompakt bir şekilde özetle.");
        submit(prompt);
        return true;
    }

    // 11. /incele, /review
    if (cmd == QLatin1String("incele") || cmd == QLatin1String("review")) {
        QString prompt = QCoreApplication::translate("Orbital", "Lütfen çalışma alanındaki commit edilmemiş değişiklikleri (`git diff` ve `git status`) incele. "
                                        "Olası mantık hatalarını, güvenlik açıklarını, performans risklerini ve eksik testleri önem sırasına göre raporla.");
        if (!args.isEmpty())
            prompt += QStringLiteral(" Ekstra talimat: %1").arg(args);
        submit(prompt);
        return true;
    }

    // 12. /duzelt, /fix
    if (cmd == QLatin1String("duzelt") || cmd == QLatin1String("fix")) {
        if (args.isEmpty()) {
            m_chat->addUser(QStringLiteral("/") + name, {});
            m_chat->addError(QCoreApplication::translate("Orbital", "Kullanım: `/duzelt <hata mesajı veya dosya>`"));
            Q_EMIT scrollToEnd();
            return true;
        }
        const QString prompt = QCoreApplication::translate("Orbital", "Lütfen şu hatayı veya sorunu detaylıca analiz edip adım adım onar: %1").arg(args);
        submit(prompt);
        return true;
    }

    // 13. /commit
    if (cmd == QLatin1String("commit")) {
        QString prompt = QCoreApplication::translate("Orbital", "Lütfen `git status` ve `git diff` ile yapılan son değişiklikleri incele. "
                                        "Conventional Commits standardına uygun (feat, fix, docs, refactor vb.), açıklayıcı bir commit mesajı öner.");
        if (!args.isEmpty())
            prompt += QCoreApplication::translate("Orbital", " Kullanıcı notu: %1").arg(args);
        submit(prompt);
        return true;
    }

    // 14. /test
    if (cmd == QLatin1String("test")) {
        if (args.isEmpty()) {
            m_chat->addUser(QStringLiteral("/") + name, {});
            m_chat->addError(QCoreApplication::translate("Orbital", "Kullanım: `/test <dosya veya fonksiyon adı>`"));
            Q_EMIT scrollToEnd();
            return true;
        }
        const QString prompt = QCoreApplication::translate("Orbital", "Lütfen şu dosya veya bileşen için kapsamlı, uç durumları kapsayan birim testleri (unit test) yaz: %1").arg(args);
        submit(prompt);
        return true;
    }

    // 15. /dokuman, /docs
    if (cmd == QLatin1String("dokuman") || cmd == QLatin1String("docs")) {
        if (args.isEmpty()) {
            m_chat->addUser(QStringLiteral("/") + name, {});
            m_chat->addError(QCoreApplication::translate("Orbital", "Kullanım: `/dokuman <dosya veya kod>`"));
            Q_EMIT scrollToEnd();
            return true;
        }
        const QString prompt = QCoreApplication::translate("Orbital", "Lütfen şu dosya veya kod parçası için kapsamlı dokümantasyon, kullanım örnekleri ve açıklamalar hazırla: %1").arg(args);
        submit(prompt);
        return true;
    }

    return false;
}

void AppController::retryLastTurn()
{
    if (busy() || !m_engine)
        return;
    const QString prompt = m_chat->lastUserPrompt();
    if (!prompt.isEmpty())
        submit(prompt);
}

void AppController::renameSession(const QString &id, const QString &newTitle)
{
    const QString trimmed = newTitle.trimmed();
    if (trimmed.isEmpty() || !m_engine)
        return;
    m_engine->renameSession(id, trimmed, [this, id, trimmed](const QString &error) {
        if (!error.isEmpty()) {
            Q_EMIT toast(QCoreApplication::translate("Orbital", "Yeniden adlandırılamadı: %1").arg(error));
        } else {
            if (id == m_sessionId) {
                m_sessionTitle = trimmed;
                Q_EMIT sessionChanged();
            }
            refreshSessions();
            Q_EMIT toast(QCoreApplication::translate("Orbital", "Sohbet adı güncellendi"));
        }
    });
}

void AppController::exportChatAsMarkdown()
{
    const QString md = m_chat->exportMarkdown(m_sessionTitle, projectName());
    copyText(md);
    Q_EMIT toast(QCoreApplication::translate("Orbital", "Sohbet Markdown olarak panoya kopyalandı"));
}

QString AppController::formatDroppedUrl(const QUrl &url) const
{
    if (!url.isLocalFile())
        return url.toString();
    const QString local = url.toLocalFile();
    QDir projectDir(m_directory);
    if (!m_directory.isEmpty() && local.startsWith(m_directory)) {
        const QString rel = projectDir.relativeFilePath(local);
        return rel.contains(QLatin1Char(' ')) ? QStringLiteral("\"%1\"").arg(rel) : rel;
    }
    return local.contains(QLatin1Char(' ')) ? QStringLiteral("\"%1\"").arg(local) : local;
}

// ---------------------------------------------------------------- settings

QVariantList AppController::skillList() const
{
    QVariantList out;
    for (const Skill &s : m_skills->skills())
        out << QVariantMap{{QStringLiteral("name"), s.name},       {QStringLiteral("description"), s.description},
                           {QStringLiteral("body"), s.body},       {QStringLiteral("dir"), s.dir},
                           {QStringLiteral("origin"), s.origin},   {QStringLiteral("enabled"), s.enabled},
                           {QStringLiteral("editable"), s.editable()}};
    return out;
}

QString AppController::saveSkill(const QString &original, const QString &name, const QString &description,
                                 const QString &body)
{
    QString error;
    if (!m_skills->save(original, name, description, body, &error))
        return error;
    m_settingsDirty = true;
    refreshCommands();
    return {};
}

QString AppController::deleteSkill(const QString &name)
{
    QString error;
    if (!m_skills->remove(name, &error))
        return error;
    m_settingsDirty = true;
    refreshCommands();
    return {};
}

void AppController::setSkillEnabled(const QString &name, bool enabled)
{
    m_skills->setEnabled(name, enabled);
    m_settingsDirty = true;
    refreshCommands();
}

QString AppController::importSkill(const QUrl &folder)
{
    QString error;
    if (!m_skills->importFolder(folder.toLocalFile(), &error))
        return error;
    m_settingsDirty = true;
    refreshCommands();
    return {};
}

void AppController::githubGet(const QUrl &url, std::function<void(const QByteArray &, const QString &)> done)
{
    QNetworkRequest req(url);
    req.setTransferTimeout(30000);
    req.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("Orbital"));
    req.setRawHeader("Accept", "application/vnd.github+json");
    QNetworkReply *reply = m_nam->get(req);
    connect(reply, &QNetworkReply::finished, this, [reply, done] {
        reply->deleteLater();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (status == 404)
            done({}, QCoreApplication::translate("Orbital", "Bulunamadı (depo gizli ya da adres yanlış olabilir)."));
        else if (status == 403 || status == 429)
            done({}, QCoreApplication::translate("Orbital", "GitHub istek sınırına ulaşıldı, biraz sonra tekrar dene."));
        else if (reply->error() != QNetworkReply::NoError)
            done({}, reply->errorString());
        else
            done(reply->readAll(), {});
    });
}

void AppController::installSkillFromGitHub(const QString &input)
{
    // github.com/{owner}/{repo}[/tree|blob/{ref}/{path}] or plain owner/repo.
    static const QRegularExpression full(QStringLiteral(
        R"(^(?:https?://)?(?:www\.)?github\.com/([\w.-]+)/([\w.-]+?)(?:\.git)?(?:/(?:tree|blob)/([^/]+)(?:/(.*?))?)?/?(?:[?#].*)?$)"));
    static const QRegularExpression shorthand(QStringLiteral(R"(^([\w.-]+)/([\w.-]+)$)"));
    const QString text = input.trimmed();
    QRegularExpressionMatch m = full.match(text);
    if (!m.hasMatch())
        m = shorthand.match(text);
    if (!m.hasMatch()) {
        Q_EMIT githubSkillDone(false, QCoreApplication::translate("Orbital", "Geçerli bir GitHub adresi gir (ör. github.com/kullanıcı/depo)."));
        return;
    }
    const QString owner = m.captured(1), repo = m.captured(2);
    QString path = m.captured(4);
    if (path.endsWith(QStringLiteral("SKILL.md")))
        path = path.section(QLatin1Char('/'), 0, -2);
    while (path.endsWith(QLatin1Char('/')))
        path.chop(1);
    const QString api = QStringLiteral("https://api.github.com/repos/%1/%2").arg(owner, repo);

    auto fail = [this](const QString &message) { Q_EMIT githubSkillDone(false, message); };

    // Step 3: download every file of the found skills into staging, then import them.
    auto download = [this, owner, repo, fail](const QString &ref, const QStringList &skillDirs, const QStringList &files) {
        const QString staging = Paths::dataDir() + QStringLiteral("/store-staging/github");
        QDir(staging).removeRecursively();
        auto remaining = std::make_shared<QStringList>(files);
        auto next = std::make_shared<std::function<void()>>();
        *next = [this, owner, repo, ref, skillDirs, staging, remaining, next, fail] {
            if (remaining->isEmpty()) {
                QStringList installed, errors;
                for (const QString &dir : skillDirs) {
                    QString error, name;
                    if (m_skills->importFolder(staging + QStringLiteral("/files/") + dir, &error, true, &name))
                        installed << name;
                    else
                        errors << error;
                }
                QDir(staging).removeRecursively();
                // Break the self-reference once this call has returned (it runs inside *next).
                QTimer::singleShot(0, this, [next] { *next = nullptr; });
                m_settingsDirty = true;
                refreshCommands();
                if (installed.isEmpty())
                    fail(errors.value(0, QCoreApplication::translate("Orbital", "Skill yüklenemedi.")));
                else
                    Q_EMIT githubSkillDone(true, installed.size() == 1
                                                     ? QCoreApplication::translate("Orbital", "'%1' skill'i yüklendi.").arg(installed.first())
                                                     : QCoreApplication::translate("Orbital", "%1 skill yüklendi: %2").arg(installed.size()).arg(installed.join(QStringLiteral(", "))));
                return;
            }
            const QString file = remaining->takeFirst();
            QStringList parts = file.split(QLatin1Char('/'));
            for (QString &p : parts)
                p = QString::fromLatin1(QUrl::toPercentEncoding(p));
            const QUrl url(QStringLiteral("https://raw.githubusercontent.com/%1/%2/%3/%4")
                               .arg(owner, repo, QString::fromLatin1(QUrl::toPercentEncoding(ref)), parts.join(QLatin1Char('/'))));
            githubGet(url, [staging, file, next, fail](const QByteArray &data, const QString &error) {
                if (!error.isEmpty()) {
                    QDir(staging).removeRecursively();
                    fail(QStringLiteral("%1 indirilemedi: %2").arg(file, error));
                    *next = nullptr;
                    return;
                }
                const QString dst = staging + QStringLiteral("/files/") + file;
                QDir().mkpath(QFileInfo(dst).absolutePath());
                QFile f(dst);
                if (f.open(QIODevice::WriteOnly))
                    f.write(data);
                (*next)();
            });
        };
        (*next)();
    };

    // Step 2: list the repository tree and pick the folders that hold a SKILL.md.
    auto listTree = [this, api, path, download, fail](const QString &ref) {
        githubGet(QUrl(api + QStringLiteral("/git/trees/%1?recursive=1").arg(QString::fromLatin1(QUrl::toPercentEncoding(ref)))),
                  [path, ref, download, fail](const QByteArray &data, const QString &error) {
            if (!error.isEmpty())
                return fail(error);
            const QString prefix = path.isEmpty() ? QString() : path + QLatin1Char('/');
            QStringList skillDirs;
            QList<QPair<QString, qint64>> blobs;
            for (const QJsonValue &v : QJsonDocument::fromJson(data).object().value(QStringLiteral("tree")).toArray()) {
                const QJsonObject o = v.toObject();
                const QString p = o.value(QStringLiteral("path")).toString();
                if (o.value(QStringLiteral("type")).toString() != QLatin1String("blob") || p.split(QLatin1Char('/')).contains(QStringLiteral("..")))
                    continue;
                if (!prefix.isEmpty() && !p.startsWith(prefix) && p != path + QStringLiteral("/SKILL.md"))
                    continue;
                blobs << qMakePair(p, qint64(o.value(QStringLiteral("size")).toDouble()));
                if (p == QLatin1String("SKILL.md") || p.endsWith(QStringLiteral("/SKILL.md")))
                    skillDirs << (p.contains(QLatin1Char('/')) ? p.section(QLatin1Char('/'), 0, -2) : QString());
            }
            if (skillDirs.isEmpty())
                return fail(QCoreApplication::translate("Orbital", "Bu adreste SKILL.md içeren bir klasör bulunamadı."));
            // A skill folder nested inside another one belongs to its parent.
            std::sort(skillDirs.begin(), skillDirs.end());
            QStringList roots;
            for (const QString &d : std::as_const(skillDirs))
                if (std::none_of(roots.begin(), roots.end(), [&d](const QString &r) { return r.isEmpty() || d.startsWith(r + QLatin1Char('/')); }))
                    roots << d;
            if (roots.size() > 50)
                return fail(QCoreApplication::translate("Orbital", "Bu adreste çok fazla skill var (%1); belirli bir klasörün adresini gir.").arg(roots.size()));
            QStringList files;
            qint64 total = 0;
            for (const auto &[p, size] : std::as_const(blobs)) {
                if (std::none_of(roots.begin(), roots.end(), [&p](const QString &r) { return r.isEmpty() || p.startsWith(r + QLatin1Char('/')); }))
                    continue;
                files << p;
                total += size;
            }
            if (files.size() > 500 || total > 30 * 1024 * 1024)
                return fail(QCoreApplication::translate("Orbital", "Skill dosyaları çok büyük (%1 dosya, %2 MB).").arg(files.size()).arg(total / (1024 * 1024)));
            download(ref, roots, files);
        });
    };

    // Step 1: resolve the branch when the URL does not name one.
    if (!m.captured(3).isEmpty()) {
        listTree(m.captured(3));
        return;
    }
    githubGet(QUrl(api), [listTree, fail](const QByteArray &data, const QString &error) {
        if (!error.isEmpty())
            return fail(error);
        const QString branch = QJsonDocument::fromJson(data).object().value(QStringLiteral("default_branch")).toString();
        listTree(branch.isEmpty() ? QStringLiteral("main") : branch);
    });
}

QVariantList AppController::pluginList() const
{
    QVariantList out;
    for (const Plugin &p : m_plugins->plugins())
        out << QVariantMap{{QStringLiteral("id"), p.id},
                           {QStringLiteral("name"), p.name},
                           {QStringLiteral("version"), p.version},
                           {QStringLiteral("description"), p.description},
                           {QStringLiteral("author"), p.author},
                           {QStringLiteral("dir"), p.dir},
                           {QStringLiteral("enabled"), p.enabled},
                           {QStringLiteral("error"), p.error},
                           {QStringLiteral("summary"), p.summary().join(QStringLiteral(" · "))}};
    return out;
}

void AppController::setPluginEnabled(const QString &id, bool enabled)
{
    m_plugins->setEnabled(id, enabled);
    reloadExtensions();
    m_settingsDirty = true;
}

QString AppController::removePlugin(const QString &id)
{
    QString error;
    if (!m_plugins->remove(id, &error))
        return error;
    reloadExtensions();
    m_settingsDirty = true;
    return {};
}

QString AppController::createPlugin(const QString &id)
{
    QString error;
    if (!m_plugins->create(id, id, &error))
        return error;
    reloadExtensions();
    m_settingsDirty = true;
    return {};
}

QString AppController::installPlugin(const QUrl &folder)
{
    QString error;
    if (!m_plugins->install(folder.toLocalFile(), &error))
        return error;
    reloadExtensions();
    m_settingsDirty = true;
    return {};
}

// Providers users can connect with just an API key.
struct ProviderPreset
{
    const char *id;
    const char *name;
    const char *description;
    const char *type;
    const char *baseUrl;
    const char *keyUrl;
    const char *modelFilter;
    const char *color;
};

static const ProviderPreset kPresets[] = {
    {"openai", "OpenAI", "GPT ve o-serisi modeller", "openai", "https://api.openai.com/v1",
     "https://platform.openai.com/api-keys", "^(gpt-|o[0-9]|chatgpt)(?!.*(audio|realtime|transcribe|tts|image|search))", "#10a37f"},
    {"anthropic", "Anthropic", "Claude modelleri", "anthropic", "https://api.anthropic.com",
     "https://console.anthropic.com/settings/keys", "", "#d97757"},
    {"gemini", "Google Gemini", "Gemini modelleri", "openai", "https://generativelanguage.googleapis.com/v1beta/openai",
     "https://aistudio.google.com/apikey", "^gemini(?!.*(embedding|tts|image|live))", "#4285f4"},
    {"openrouter", "OpenRouter", "Tek anahtarla yüzlerce model", "openai", "https://openrouter.ai/api/v1",
     "https://openrouter.ai/keys", "", "#6467f2"},
    {"deepseek", "DeepSeek", "DeepSeek sohbet ve akıl yürütme modelleri", "openai", "https://api.deepseek.com/v1",
     "https://platform.deepseek.com/api_keys", "", "#4d6bfe"},
    {"groq", "Groq", "Çok hızlı açık modeller", "openai", "https://api.groq.com/openai/v1",
     "https://console.groq.com/keys", "^(?!.*(whisper|tts|guard|playai)).*$", "#f55036"},
    {"mistral", "Mistral", "Mistral ve Codestral modelleri", "openai", "https://api.mistral.ai/v1",
     "https://console.mistral.ai/api-keys", "^(?!.*(embed|moderation|ocr)).*$", "#fa520f"},
    {"xai", "xAI", "Grok modelleri", "openai", "https://api.x.ai/v1", "https://console.x.ai", "^grok(?!.*image)", "#7c7c84"},
};

static const ProviderPreset *findPreset(const QString &id)
{
    for (const ProviderPreset &p : kPresets)
        if (id == QLatin1String(p.id))
            return &p;
    return nullptr;
}

QVariantList AppController::providerCatalog() const
{
    const QJsonObject configured = Config::raw().value(QStringLiteral("providers")).toObject();
    const auto connected = [&configured](const QString &id) {
        if (!configured.contains(id))
            return false;
        ProviderConfig p;
        p.apiKey = configured.value(id).toObject().value(QStringLiteral("apiKey")).toString();
        return !p.resolvedApiKey().isEmpty();
    };
    QVariantList out;
    for (const ProviderPreset &p : kPresets)
        out << QVariantMap{{QStringLiteral("id"), QString::fromLatin1(p.id)},
                           {QStringLiteral("name"), QString::fromUtf8(p.name)},
                           {QStringLiteral("description"), QString::fromUtf8(p.description)},
                           {QStringLiteral("keyUrl"), QString::fromLatin1(p.keyUrl)},
                           {QStringLiteral("color"), QString::fromLatin1(p.color)},
                           {QStringLiteral("custom"), false},
                           {QStringLiteral("connected"), connected(QString::fromLatin1(p.id))}};
    for (auto it = configured.begin(); it != configured.end(); ++it) {
        if (findPreset(it.key()))
            continue;
        const QJsonObject o = it.value().toObject();
        out << QVariantMap{{QStringLiteral("id"), it.key()},
                           {QStringLiteral("name"), o.value(QStringLiteral("name")).toString(it.key())},
                           {QStringLiteral("description"), o.value(QStringLiteral("baseURL")).toString()},
                           {QStringLiteral("keyUrl"), QString()},
                           {QStringLiteral("color"), QStringLiteral("#8a8a93")},
                           {QStringLiteral("custom"), true},
                           {QStringLiteral("connected"), true}};
    }
    return out;
}

void AppController::connectProvider(const QString &id, const QString &apiKey)
{
    const ProviderPreset *preset = findPreset(id);
    const QJsonObject existing = Config::raw().value(QStringLiteral("providers")).toObject().value(id).toObject();
    if (!preset && existing.isEmpty()) {
        Q_EMIT providerResult(id, false, QCoreApplication::translate("Orbital", "Bilinmeyen sağlayıcı."));
        return;
    }
    ProviderConfig p;
    p.id = id;
    p.name = preset ? QString::fromUtf8(preset->name) : existing.value(QStringLiteral("name")).toString(id);
    p.type = preset ? QString::fromLatin1(preset->type) : existing.value(QStringLiteral("type")).toString(QStringLiteral("openai"));
    p.baseUrl = preset ? QString::fromLatin1(preset->baseUrl) : existing.value(QStringLiteral("baseURL")).toString();
    p.modelFilter = preset ? QString::fromLatin1(preset->modelFilter) : existing.value(QStringLiteral("modelFilter")).toString();
    p.apiKey = apiKey.trimmed();
    if (p.apiKey.isEmpty()) {
        Q_EMIT providerResult(id, false, QCoreApplication::translate("Orbital", "API anahtarını yapıştır."));
        return;
    }
    testProvider(m_nam, p, [this, p](bool ok, const QString &message, const QStringList &models) {
        if (!ok) {
            Q_EMIT providerResult(p.id, false, message);
            return;
        }
        QJsonObject entry{{QStringLiteral("name"), p.name},
                          {QStringLiteral("type"), p.type},
                          {QStringLiteral("baseURL"), p.baseUrl},
                          {QStringLiteral("apiKey"), p.apiKey}};
        if (!p.modelFilter.isEmpty())
            entry.insert(QStringLiteral("modelFilter"), p.modelFilter);
        if (p.type == QLatin1String("anthropic")) // no live listing in the chat path: keep what we found
            entry.insert(QStringLiteral("models"), QJsonArray::fromStringList(models));
        QJsonObject config = Config::raw();
        QJsonObject providers = config.value(QStringLiteral("providers")).toObject();
        providers.insert(p.id, entry);
        config.insert(QStringLiteral("providers"), providers);
        Config::saveRaw(config, nullptr);
        m_settingsDirty = true;
        Q_EMIT providerResult(p.id, true, message);
    });
}

void AppController::addCustomProvider(const QString &name, const QString &baseUrl, const QString &apiKey)
{
    const QString id = SkillManager::sanitizeName(name);
    if (id.isEmpty() || baseUrl.trimmed().isEmpty()) {
        Q_EMIT providerResult(QStringLiteral("custom"), false, QCoreApplication::translate("Orbital", "Ad ve adres gerekli."));
        return;
    }
    QString url = baseUrl.trimmed();
    while (url.endsWith(QLatin1Char('/')))
        url.chop(1);
    ProviderConfig p;
    p.id = id;
    p.name = name.trimmed();
    p.type = QStringLiteral("openai");
    p.baseUrl = url;
    p.apiKey = apiKey.trimmed();
    testProvider(m_nam, p, [this, p](bool ok, const QString &message, const QStringList &) {
        if (!ok) {
            Q_EMIT providerResult(QStringLiteral("custom"), false, message);
            return;
        }
        QJsonObject config = Config::raw();
        QJsonObject providers = config.value(QStringLiteral("providers")).toObject();
        providers.insert(p.id, QJsonObject{{QStringLiteral("name"), p.name},
                                           {QStringLiteral("type"), p.type},
                                           {QStringLiteral("baseURL"), p.baseUrl},
                                           {QStringLiteral("apiKey"), p.apiKey}});
        config.insert(QStringLiteral("providers"), providers);
        Config::saveRaw(config, nullptr);
        m_settingsDirty = true;
        Q_EMIT providerResult(QStringLiteral("custom"), true, message);
    });
}

void AppController::disconnectProvider(const QString &id)
{
    removeProvider(id);
}

QVariantList AppController::providerList() const
{
    QVariantList out;
    const QJsonObject providers = Config::raw().value(QStringLiteral("providers")).toObject();
    for (auto it = providers.begin(); it != providers.end(); ++it) {
        const QJsonObject p = it.value().toObject();
        QStringList models;
        for (const QJsonValue &m : p.value(QStringLiteral("models")).toArray())
            models << m.toString();
        out << QVariantMap{{QStringLiteral("id"), it.key()},
                           {QStringLiteral("name"), p.value(QStringLiteral("name")).toString(it.key())},
                           {QStringLiteral("type"), p.value(QStringLiteral("type")).toString(QStringLiteral("openai"))},
                           {QStringLiteral("baseURL"), p.value(QStringLiteral("baseURL")).toString()},
                           {QStringLiteral("apiKey"), p.value(QStringLiteral("apiKey")).toString()},
                           {QStringLiteral("models"), models.join(QStringLiteral(", "))}};
    }
    return out;
}

void AppController::saveProvider(const QString &id, const QVariantMap &fields)
{
    QJsonObject config = Config::raw();
    QJsonObject providers = config.value(QStringLiteral("providers")).toObject();
    QJsonObject p = providers.value(id).toObject();
    for (auto it = fields.begin(); it != fields.end(); ++it) {
        if (it.key() == QLatin1String("models")) {
            QJsonArray models;
            for (const QString &m : it.value().toString().split(QLatin1Char(','), Qt::SkipEmptyParts))
                models << m.trimmed();
            p.insert(QStringLiteral("models"), models);
        } else {
            p.insert(it.key(), it.value().toString());
        }
    }
    providers.insert(id, p);
    config.insert(QStringLiteral("providers"), providers);
    Config::saveRaw(config, nullptr);
    m_settingsDirty = true;
}

QString AppController::addProvider(const QString &name)
{
    const QString id = SkillManager::sanitizeName(name);
    if (id.isEmpty())
        return {};
    saveProvider(id, {{QStringLiteral("name"), name},
                      {QStringLiteral("type"), QStringLiteral("openai")},
                      {QStringLiteral("baseURL"), QStringLiteral("http://localhost:1234/v1")}});
    return id;
}

void AppController::removeProvider(const QString &id)
{
    QJsonObject config = Config::raw();
    QJsonObject providers = config.value(QStringLiteral("providers")).toObject();
    providers.remove(id);
    config.insert(QStringLiteral("providers"), providers);
    Config::saveRaw(config, nullptr);
    m_settingsDirty = true;
}

QVariantMap AppController::permissionMap() const
{
    return Config::raw().value(QStringLiteral("permissions")).toObject().toVariantMap();
}

void AppController::setPermission(const QString &tool, const QString &policy)
{
    QJsonObject config = Config::raw();
    QJsonObject perms = config.value(QStringLiteral("permissions")).toObject();
    perms.insert(tool, policy);
    config.insert(QStringLiteral("permissions"), perms);
    Config::saveRaw(config, nullptr);
    m_settingsDirty = true; // the engine reads permissions at startup
}

int AppController::maxSteps() const
{
    return Config::maxSteps();
}

void AppController::setMaxSteps(int steps)
{
    QJsonObject config = Config::raw();
    config.insert(QStringLiteral("maxSteps"), steps);
    Config::saveRaw(config, nullptr);
}

QString AppController::opencodeVersion() const
{
    return OpencodeEngine::version();
}

void AppController::setOpencodeVersion(const QString &version)
{
    QJsonObject config = Config::raw();
    QJsonObject oc = config.value(QStringLiteral("opencode")).toObject();
    oc.insert(QStringLiteral("version"), version.trimmed());
    config.insert(QStringLiteral("opencode"), oc);
    Config::saveRaw(config, nullptr);
    m_settingsDirty = true;
}

QVariantMap AppController::paths() const
{
    return {{QStringLiteral("config"), Config::file()},
            {QStringLiteral("skills"), Paths::skillsDir()},
            {QStringLiteral("plugins"), Paths::pluginsDir()},
            {QStringLiteral("data"), Paths::dataDir()},
            {QStringLiteral("engine"), Paths::dataDir() + QStringLiteral("/engine")},
            {QStringLiteral("opencodeHome"), OpencodeEngine::homeDir()}};
}

// ---------------------------------------------------------------- store

QString AppController::storeUrl() const
{
    const QString env = qEnvironmentVariable("ORBITAL_STORE_URL");
    if (!env.isEmpty())
        return env;
    return Config::raw().value(QStringLiteral("storeUrl"))
        .toString(QStringLiteral("https://orbital.oedge.xyz/store"));
}

void AppController::fetchStoreFile(const QString &path, std::function<void(const QByteArray &, const QString &)> done)
{
    const QString base = storeUrl();
    if (base.startsWith(QLatin1Char('/')) || base.startsWith(QStringLiteral("file:"))) {
        QFile f(QUrl(base).isLocalFile() ? QUrl(base).toLocalFile() + QLatin1Char('/') + path : base + QLatin1Char('/') + path);
        if (!f.open(QIODevice::ReadOnly)) {
            done({}, f.errorString());
            return;
        }
        done(f.readAll(), {});
        return;
    }
    QUrl url(base + QLatin1Char('/') + path);
    QUrlQuery query(url);
    query.addQueryItem(QStringLiteral("_t"), QString::number(QDateTime::currentMSecsSinceEpoch()));
    url.setQuery(query);

    QNetworkRequest req(url);
    req.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
    req.setRawHeader("Cache-Control", "no-cache, no-store, must-revalidate");
    req.setRawHeader("Pragma", "no-cache");
    req.setTransferTimeout(20000);
    QNetworkReply *reply = m_nam->get(req);
    connect(reply, &QNetworkReply::finished, this, [reply, done] {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            done({}, reply->errorString());
            return;
        }
        done(reply->readAll(), {});
    });
}

static QString installedPath(const QString &type, const QString &id)
{
    return type == QLatin1String("plugin") ? Paths::pluginsDir() + QLatin1Char('/') + id + QStringLiteral("/plugin.json")
                                           : Paths::skillsDir() + QLatin1Char('/') + id + QStringLiteral("/SKILL.md");
}

QVariantList AppController::storeItems() const
{
    QVariantList out;
    for (const QVariant &v : m_store) {
        QVariantMap m = v.toMap();
        const QString id = m.value(QStringLiteral("id")).toString();
        m.insert(QStringLiteral("installed"), QFile::exists(installedPath(m.value(QStringLiteral("type")).toString(), id)));
        m.insert(QStringLiteral("busy"), m_storeBusy.contains(id));
        out << m;
    }
    return out;
}

void AppController::loadStore()
{
    m_storeLoading = true;
    m_storeError.clear();
    Q_EMIT storeChanged();
    fetchStoreFile(QStringLiteral("index.json"), [this](const QByteArray &data, const QString &error) {
        m_storeLoading = false;
        if (!error.isEmpty()) {
            m_storeError = QCoreApplication::translate("Orbital", "Mağazaya ulaşılamadı: %1").arg(error);
        } else {
            m_store = QJsonDocument::fromJson(data).object().value(QStringLiteral("items")).toArray().toVariantList();
            if (m_store.isEmpty())
                m_storeError = QCoreApplication::translate("Orbital", "Mağaza kataloğu okunamadı.");
        }
        Q_EMIT storeChanged();
    });
}

void AppController::syncOfficialSkills()
{
    fetchStoreFile(QStringLiteral("index.json"), [this](const QByteArray &data, const QString &error) {
        if (!error.isEmpty())
            return;
        const QJsonArray items = QJsonDocument::fromJson(data).object().value(QStringLiteral("items")).toArray();
        if (items.isEmpty())
            return;

        // Auto-sync all official skills from the GitHub Pages store
        auto remaining = std::make_shared<QList<QJsonObject>>();
        for (const QJsonValue &v : items) {
            const QJsonObject item = v.toObject();
            if (item.value(QStringLiteral("type")).toString() == QLatin1String("skill"))
                remaining->append(item);
        }

        auto updatedCount = std::make_shared<int>(0);
        auto syncNext = std::make_shared<std::function<void()>>();
        *syncNext = [this, remaining, updatedCount, syncNext] {
            if (remaining->isEmpty()) {
                if (*updatedCount > 0) {
                    reloadExtensions();
                    refreshCommands();
                    m_settingsDirty = true;
                }
                *syncNext = nullptr;
                return;
            }
            const QJsonObject item = remaining->takeFirst();
            const QString id = item.value(QStringLiteral("id")).toString();
            const QString targetDir = Paths::skillsDir() + QLatin1Char('/') + id;
            const QString skillPath = targetDir + QStringLiteral("/SKILL.md");

            fetchStoreFile(QStringLiteral("skills/") + id + QStringLiteral("/SKILL.md"),
                           [this, targetDir, skillPath, updatedCount, syncNext](const QByteArray &content, const QString &err) {
                               if (err.isEmpty() && !content.isEmpty()) {
                                   bool changed = true;
                                   QFile cur(skillPath);
                                   if (cur.open(QIODevice::ReadOnly)) {
                                       if (cur.readAll() == content)
                                           changed = false;
                                       cur.close();
                                   }
                                   if (changed) {
                                       QDir().mkpath(targetDir);
                                       if (cur.open(QIODevice::WriteOnly)) {
                                           cur.write(content);
                                           cur.close();
                                           (*updatedCount)++;
                                       }
                                   }
                               }
                               (*syncNext)();
                           });
        };
        (*syncNext)();
    });
}

void AppController::installStoreItem(const QString &id)
{
    QVariantMap item;
    for (const QVariant &v : std::as_const(m_store))
        if (v.toMap().value(QStringLiteral("id")).toString() == id)
            item = v.toMap();
    if (item.isEmpty() || m_storeBusy.contains(id))
        return;
    const QString type = item.value(QStringLiteral("type")).toString();
    const QStringList files = item.value(QStringLiteral("files")).toStringList();
    const QString target = (type == QLatin1String("plugin") ? Paths::pluginsDir() : Paths::skillsDir()) + QLatin1Char('/') + id;
    const QString staging = Paths::dataDir() + QStringLiteral("/store-staging/") + id;
    QDir(staging).removeRecursively();
    m_storeBusy << id;
    Q_EMIT storeChanged();

    // Download every file into a staging folder, then move it into place in one step.
    auto remaining = std::make_shared<QStringList>(files);
    auto failed = std::make_shared<QString>();
    auto next = std::make_shared<std::function<void()>>();
    *next = [this, id, type, target, staging, remaining, failed, next] {
        if (remaining->isEmpty() || !failed->isEmpty()) {
            m_storeBusy.removeAll(id);
            if (failed->isEmpty()) {
                QDir(target).removeRecursively();
                QDir().mkpath(QFileInfo(target).absolutePath());
                QDir().rename(staging, target);
                reloadExtensions();
                refreshCommands();
                m_settingsDirty = true;
                if (type == QLatin1String("plugin"))
                    applySettings(); // plugins hook into the engine at startup
                else
                    m_settingsDirty = true;
                Q_EMIT storeItemDone(id, true, QCoreApplication::translate("Orbital", "Yüklendi"));
            } else {
                QDir(staging).removeRecursively();
                Q_EMIT storeItemDone(id, false, *failed);
            }
            Q_EMIT storeChanged();
            *next = nullptr; // break the self-reference
            return;
        }
        const QString rel = remaining->takeFirst();
        if (rel.contains(QStringLiteral(".."))) {
            *failed = QCoreApplication::translate("Orbital", "Geçersiz dosya yolu: %1").arg(rel);
            (*next)();
            return;
        }
        fetchStoreFile(type + QStringLiteral("s/") + id + QLatin1Char('/') + rel,
                       [staging, rel, failed, next](const QByteArray &data, const QString &error) {
                           if (!error.isEmpty()) {
                               *failed = QCoreApplication::translate("Orbital", "İndirilemedi (%1): %2").arg(rel, error);
                           } else {
                               const QString path = staging + QLatin1Char('/') + rel;
                               QDir().mkpath(QFileInfo(path).absolutePath());
                               QFile f(path);
                               if (f.open(QIODevice::WriteOnly)) {
                                   f.write(data);
                                   f.close();
                                   if (rel.endsWith(QStringLiteral(".sh")))
                                       f.setPermissions(f.permissions() | QFile::ExeOwner | QFile::ExeUser);
                               } else {
                                   *failed = f.errorString();
                               }
                           }
                           (*next)();
                       });
    };
    (*next)();
}

void AppController::removeStoreItem(const QString &id)
{
    for (const QVariant &v : std::as_const(m_store)) {
        const QVariantMap m = v.toMap();
        if (m.value(QStringLiteral("id")).toString() != id)
            continue;
        const QString type = m.value(QStringLiteral("type")).toString();
        QString error;
        const bool ok = type == QLatin1String("plugin") ? m_plugins->remove(id, &error) : m_skills->remove(id, &error);
        reloadExtensions();
        refreshCommands();
        m_settingsDirty = true;
        if (type == QLatin1String("plugin"))
            applySettings();
        Q_EMIT storeItemDone(id, ok, ok ? QCoreApplication::translate("Orbital", "Kaldırıldı") : error);
        Q_EMIT storeChanged();
        return;
    }
}

void AppController::applySettings()
{
    if (!m_settingsDirty)
        return;
    m_settingsDirty = false;
    reloadExtensions();
    switchEngine(engineId());
    Q_EMIT toast(QCoreApplication::translate("Orbital", "Ayarlar uygulandı"));
}

// ---------------------------------------------------------------- EdgeAccount

bool AppController::accountSignedIn() const
{
    return m_account->signedIn();
}

bool AppController::accountBusy() const
{
    return m_account->busy();
}

QString AppController::accountEmail() const
{
    return m_account->email();
}

QString AppController::accountName() const
{
    return m_account->name();
}

void AppController::accountSignIn()
{
    m_account->signIn();
}

void AppController::accountCancel()
{
    m_account->cancel();
}

void AppController::accountSignOut()
{
    m_account->signOut();
    Q_EMIT toast(QCoreApplication::translate("Orbital", "EdgeAccount oturumu kapatıldı."));
}

QString AppController::appVersion() const
{
    const QString ver = QCoreApplication::applicationVersion();
    return ver.isEmpty() ? QStringLiteral(ORBITAL_SURUM) : ver;
}

// Microsoft Store (MSIX) kurulumunda güncellemeleri Store yapar; uygulama kendini güncellemez (Store politikası).
static bool storePaketiMi()
{
#ifdef Q_OS_WIN
    UINT32 uzunluk = 0;
    return GetCurrentPackageFullName(&uzunluk, nullptr) != APPMODEL_ERROR_NO_PACKAGE;
#else
    return false;
#endif
}

// Store sürümünde, 3 ayrı günde kullanıldıktan sonra yalnız bir kez değerlendirme önerilir.
// Yanıt yazılırken araya girmez; o durumda bir sonraki açılışa kalır.
void AppController::maybeSuggestReview()
{
    const bool test = qEnvironmentVariableIsSet("ORBITAL_PUAN_TEST");
    if (!storePaketiMi() && !test)
        return;
    QSettings s;
    const QString today = QDate::currentDate().toString(Qt::ISODate);
    int days = s.value(QStringLiteral("puan/gun"), 0).toInt();
    if (s.value(QStringLiteral("puan/sonGun")).toString() != today) {
        s.setValue(QStringLiteral("puan/gun"), ++days);
        s.setValue(QStringLiteral("puan/sonGun"), today);
    }
    if ((days < 3 && !test) || s.value(QStringLiteral("puan/soruldu"), false).toBool() || busy())
        return;
    s.setValue(QStringLiteral("puan/soruldu"), true);
    Q_EMIT storeReviewSuggested();
}

void AppController::openStoreReview()
{
    QDesktopServices::openUrl(QUrl(QStringLiteral("ms-windows-store://review/?ProductId=9NCD7MMCW569")));
}

void AppController::checkForUpdates(bool silent)
{
    if (m_checkingUpdate || m_updating)
        return;
    if (storePaketiMi()) {
        if (!silent) {
            m_updateStatus = QCoreApplication::translate("Orbital", "Güncellemeler Microsoft Store üzerinden gelir.");
            Q_EMIT updateChanged();
        }
        return;
    }

    m_checkingUpdate = true;
    m_updateStatus = QCoreApplication::translate("Orbital", "Güncellemeler denetleniyor...");
    Q_EMIT updateChanged();

    auto processPayload = [this, silent](const QJsonObject &obj) -> bool {
        const QString tag = obj.value(QStringLiteral("tag_name")).toString().trimmed();
        const QString cleanTag = tag.startsWith(QLatin1Char('v')) ? tag.mid(1) : (tag.isEmpty() ? obj.value(QStringLiteral("version")).toString() : tag);
        const QString current = appVersion();

        if (cleanTag.isEmpty())
            return false;

        auto parseVer = [](const QString &v) -> QList<int> {
            QList<int> parts;
            const QStringList pieces = v.split(QLatin1Char('.'));
            for (const QString &p : pieces) {
                const QString numOnly = p.section(QRegularExpression(QStringLiteral("[^0-9]")), 0, 0);
                parts.append(numOnly.toInt());
            }
            while (parts.size() < 3)
                parts.append(0);
            return parts;
        };

        const QList<int> remote = parseVer(cleanTag);
        const QList<int> local = parseVer(current);

        bool newer = false;
        for (int i = 0; i < 3; ++i) {
            if (remote.at(i) > local.at(i)) {
                newer = true;
                break;
            } else if (remote.at(i) < local.at(i)) {
                break;
            }
        }

        m_updateVersion = cleanTag;
        m_updateNotes = obj.value(QStringLiteral("body")).toString();
        m_updateDownloadUrl.clear();
        m_updateAssetSize = 0;

        if (newer) {
            const QJsonArray assets = obj.value(QStringLiteral("assets")).toArray();
#if defined(Q_OS_MACOS)
            // Several DMGs (arm64, x86_64, universal): take the one for this Mac's processor,
            // then the universal one, then whatever DMG there is.
            const QString cpu = QSysInfo::currentCpuArchitecture() == QLatin1String("arm64") ? QStringLiteral("arm64")
                                                                                             : QStringLiteral("x86_64");
            int bestRank = 0;
            for (const QJsonValue &v : assets) {
                const QJsonObject a = v.toObject();
                const QString name = a.value(QStringLiteral("name")).toString().toLower();
                if (!name.endsWith(QStringLiteral(".dmg")))
                    continue;
                const int rank = name.contains(QStringLiteral("-") + cpu + QStringLiteral(".dmg")) ? 3
                               : name.contains(QStringLiteral("universal"))                       ? 2
                               : (!name.contains(QStringLiteral("arm64")) && !name.contains(QStringLiteral("x86_64"))) ? 1
                                                                                                    : 0;
                if (rank > bestRank) {
                    bestRank = rank;
                    m_updateDownloadUrl = a.value(QStringLiteral("browser_download_url")).toString();
                    m_updateAssetSize = a.value(QStringLiteral("size")).toInteger();
                }
            }
#endif
            for (const QJsonValue &v : assets) {
                const QJsonObject a = v.toObject();
                const QString name = a.value(QStringLiteral("name")).toString();
#if defined(Q_OS_WIN)
                // Özeti olmayan kurulum dosyası kabul edilmez.
                const QString sha = a.value(QStringLiteral("sha256")).toString().toLower();
                if (name.endsWith(QStringLiteral("-setup.exe"), Qt::CaseInsensitive) && sha.size() == 64) {
                    m_updateSha256 = sha;
                    m_updateDownloadUrl = a.value(QStringLiteral("browser_download_url")).toString();
                    m_updateAssetSize = a.value(QStringLiteral("size")).toInteger();
                    break;
                }
#elif defined(Q_OS_MACOS)
                Q_UNUSED(name) // chosen above
                break;
#else
                // A .deb install updates through the system package installer, everything else as an AppImage.
                const bool deb = qEnvironmentVariable("ORBITAL_PACKAGE") == QLatin1String("deb");
                if (name.endsWith(deb ? QStringLiteral(".deb") : QStringLiteral(".AppImage"), Qt::CaseInsensitive)) {
                    m_updateDownloadUrl = a.value(QStringLiteral("browser_download_url")).toString();
                    m_updateAssetSize = a.value(QStringLiteral("size")).toInteger();
                    break;
                }
#endif
            }

            if (!m_updateDownloadUrl.isEmpty()) {
                m_updateAvailable = true;
                m_updateStatus = QCoreApplication::translate("Orbital", "Yeni sürüm mevcut: v%1").arg(m_updateVersion);
                Q_EMIT updateChanged();
#ifdef Q_OS_WIN
                downloadWindowsSetup(); // arka planda iner; kapanırken ya da düğmeyle kurulur
                return true;
#endif
                Q_EMIT toast(QCoreApplication::translate("Orbital", "Yeni Orbital sürümü mevcut: v%1").arg(m_updateVersion));
            } else {
                m_updateAvailable = false;
                m_updateStatus = QCoreApplication::translate("Orbital", "Platformunuz için indirme paketi bulunamadı.");
                Q_EMIT updateChanged();
            }
        } else {
            // Strictly prevent downgrade: clear any download URL and mark as current
            m_updateAvailable = false;
            m_updateDownloadUrl.clear();
            m_updateStatus = QCoreApplication::translate("Orbital", "Orbital güncel (v%1).").arg(current);
            Q_EMIT updateChanged();
            if (!silent)
                Q_EMIT toast(QCoreApplication::translate("Orbital", "Orbital en güncel sürümde (v%1).").arg(current));
        }
        return true;
    };

    // Release info lives on Orbital's own server (same shape as version.json in the repo).
    QNetworkRequest req(QUrl(EdgeAccount::cloudUrl() + QStringLiteral("/guncelleme")));
    req.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("Orbital/%1").arg(appVersion()));
    req.setRawHeader("Accept", "application/json");
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    req.setTransferTimeout(15000);
    QNetworkReply *reply = m_nam->get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, silent, processPayload]() {
        reply->deleteLater();
        m_checkingUpdate = false;
        if (reply->error() == QNetworkReply::NoError) {
            const QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
            if (doc.isObject() && processPayload(doc.object()))
                return;
        }
        m_updateStatus = QCoreApplication::translate("Orbital", "Güncelleme denetlenemedi.");
        Q_EMIT updateChanged();
        if (!silent)
            Q_EMIT toast(QCoreApplication::translate("Orbital", "Güncelleme sunucusuna ulaşılamadı."));
    });
}

#ifdef Q_OS_WIN
// Kurulum dosyasını arka planda indirir ve version.json'daki SHA-256 ile doğrular.
void AppController::downloadWindowsSetup()
{
    if (m_updating || !m_updateSetup.isEmpty() || m_updateDownloadUrl.isEmpty())
        return;
    const QString dest = QDir::tempPath() + QStringLiteral("/Orbital-setup-%1.exe").arg(m_updateVersion);
    auto *file = new QFile(dest, this);
    if (!file->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        m_updateStatus = QCoreApplication::translate("Orbital", "Dosya yazılamadı: %1").arg(file->errorString());
        Q_EMIT updateChanged();
        delete file;
        return;
    }
    m_updating = true;
    m_updateProgress = 0.0;
    m_updateStatus = QCoreApplication::translate("Orbital", "İndiriliyor...");
    Q_EMIT updateChanged();
    Q_EMIT updateProgressChanged();

    QNetworkRequest req{QUrl(m_updateDownloadUrl)};
    req.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("Orbital-App"));
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    QNetworkReply *reply = m_nam->get(req);
    auto hash = std::make_shared<QCryptographicHash>(QCryptographicHash::Sha256);
    connect(reply, &QNetworkReply::downloadProgress, this, [this](qint64 received, qint64 total) {
        if (total <= 0)
            return;
        m_updateProgress = static_cast<qreal>(received) / static_cast<qreal>(total);
        m_updateStatus = QCoreApplication::translate("Orbital", "İndiriliyor: %%%1").arg(qRound(m_updateProgress * 100));
        Q_EMIT updateProgressChanged();
        Q_EMIT updateChanged();
    });
    connect(reply, &QNetworkReply::readyRead, file, [reply, file, hash] {
        const QByteArray part = reply->readAll();
        hash->addData(part);
        file->write(part);
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, file, hash, dest] {
        reply->deleteLater();
        const bool written = file->flush() && file->error() == QFileDevice::NoError;
        file->close();
        file->deleteLater();
        m_updating = false;
        const bool ok = reply->error() == QNetworkReply::NoError && written
                        && QString::fromLatin1(hash->result().toHex()) == m_updateSha256;
        if (!ok) {
            QFile::remove(dest);
            m_updateWhenReady = false;
            m_updateStatus = QCoreApplication::translate("Orbital", "İndirme başarısız: %1")
                                 .arg(reply->error() != QNetworkReply::NoError ? reply->errorString() : QStringLiteral("SHA-256"));
            Q_EMIT updateChanged();
            return;
        }
        m_updateSetup = dest;
        m_updateStatus = QCoreApplication::translate("Orbital", "v%1 indirildi; Orbital kapanınca kurulur.").arg(m_updateVersion);
        Q_EMIT updateChanged();
        if (m_updateWhenReady)
            applyUpdate();
        else
            Q_EMIT toast(m_updateStatus);
    });
}

// Sessiz kurulum: Orbital kapandıktan sonra dosyaları değiştirir. reopen: bitince yeni sürümü açar.
void AppController::runWindowsSetup(bool reopen)
{
    if (m_updateSetup.isEmpty())
        return;
    const QString setup = std::exchange(m_updateSetup, QString());
    QStringList args{QStringLiteral("/VERYSILENT"), QStringLiteral("/SUPPRESSMSGBOXES"), QStringLiteral("/NORESTART"), QStringLiteral("/SP-")};
    if (reopen)
        args << QStringLiteral("/GUNCELLE=1");
    QProcess::startDetached(setup, args);
}
#endif

void AppController::applyUpdate()
{
#ifdef Q_OS_WIN
    if (!m_updateSetup.isEmpty()) {
        runWindowsSetup(true);
        QCoreApplication::quit();
        return;
    }
    m_updateWhenReady = true;
    downloadWindowsSetup();
#else
    if (m_updating || m_updateDownloadUrl.isEmpty())
        return;

    m_updating = true;
    m_updateProgress = 0.0;
    const double mb = static_cast<double>(m_updateAssetSize) / (1024.0 * 1024.0);
    m_updateStatus = mb > 0.0 ? QCoreApplication::translate("Orbital", "İndiriliyor (%1 MB)...").arg(QString::number(mb, 'f', 1))
                              : QCoreApplication::translate("Orbital", "İndiriliyor...");
    Q_EMIT updateChanged();
    Q_EMIT updateProgressChanged();

#if defined(Q_OS_MACOS)
    const QString destFile = QDir::tempPath() + QDir::separator() + QStringLiteral("Orbital-update.dmg");
#else
    const QString appImagePath = qEnvironmentVariable("APPIMAGE");
    const QString destFile = qEnvironmentVariable("ORBITAL_PACKAGE") == QLatin1String("deb")
                                 ? (QDir::tempPath() + QDir::separator() + QStringLiteral("orbital_amd64.deb"))
                             : (!appImagePath.isEmpty())
                                 ? (appImagePath + QStringLiteral(".update"))
                                 : (QDir::tempPath() + QDir::separator() + QStringLiteral("Orbital-x86_64.AppImage"));
#endif

    QFile *file = new QFile(destFile, this);
    if (!file->open(QIODevice::WriteOnly)) {
        m_updating = false;
        m_updateStatus = QCoreApplication::translate("Orbital", "Dosya yazılamadı: %1").arg(file->errorString());
        Q_EMIT updateChanged();
        Q_EMIT toast(m_updateStatus);
        delete file;
        return;
    }

    QNetworkRequest req;
    req.setUrl(QUrl(m_updateDownloadUrl));
    req.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("Orbital-App"));
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);

    QNetworkReply *reply = m_nam->get(req);
    connect(reply, &QNetworkReply::downloadProgress, this, [this](qint64 received, qint64 total) {
        if (total > 0) {
            m_updateProgress = static_cast<qreal>(received) / static_cast<qreal>(total);
            m_updateStatus = QCoreApplication::translate("Orbital", "İndiriliyor: %%%1").arg(qRound(m_updateProgress * 100));
            Q_EMIT updateProgressChanged();
            Q_EMIT updateChanged();
        }
    });

    connect(reply, &QNetworkReply::readyRead, file, [reply, file]() {
        file->write(reply->readAll());
    });

    connect(reply, &QNetworkReply::finished, this, [this, reply, file, destFile]() {
        reply->deleteLater();
        file->flush();
        file->close();
        file->deleteLater();

        if (reply->error() != QNetworkReply::NoError) {
            QFile::remove(destFile);
            m_updating = false;
            m_updateStatus = QCoreApplication::translate("Orbital", "İndirme başarısız: %1").arg(reply->errorString());
            Q_EMIT updateChanged();
            Q_EMIT toast(m_updateStatus);
            return;
        }

        m_updateStatus = QCoreApplication::translate("Orbital", "Güncelleme uygulanıyor, yeniden başlatılıyor...");
        Q_EMIT updateChanged();

#if defined(Q_OS_MACOS)
        const QString shPath = QDir::tempPath() + QDir::separator() + QStringLiteral("orbital_update.sh");
        QFile sh(shPath);
        if (sh.open(QIODevice::WriteOnly | QIODevice::Text)) {
            QTextStream out(&sh);
            out << "#!/usr/bin/env bash\n";
            out << "sleep 2\n";
            out << "MOUNT_DIR=$(mktemp -d)\n";
            out << "hdiutil attach \"" << destFile << "\" -mountpoint \"$MOUNT_DIR\" -nobrowse -quiet\n";
            out << "TARGET_DIR=\"/Applications\"\n";
            out << "if [ ! -w \"$TARGET_DIR\" ]; then TARGET_DIR=\"$HOME/Applications\"; mkdir -p \"$TARGET_DIR\"; fi\n";
            out << "rm -rf \"$TARGET_DIR/Orbital.app\"\n";
            out << "cp -R \"$MOUNT_DIR/Orbital.app\" \"$TARGET_DIR/\"\n";
            out << "hdiutil detach \"$MOUNT_DIR\" -quiet 2>/dev/null || true\n";
            out << "xattr -cr \"$TARGET_DIR/Orbital.app\" 2>/dev/null || true\n";
            out << "rm -rf \"" << destFile << "\" \"$MOUNT_DIR\"\n";
            out << "open \"$TARGET_DIR/Orbital.app\"\n";
            out << "rm -f \"$0\"\n";
            sh.close();

            QFile::setPermissions(shPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner |
                                              QFileDevice::ReadGroup | QFileDevice::ExeGroup |
                                              QFileDevice::ReadOther | QFileDevice::ExeOther);

            QProcess::startDetached(QStringLiteral("/bin/bash"), QStringList() << shPath);
            QCoreApplication::quit();
            return;
        } else {
            m_updating = false;
            m_updateStatus = QCoreApplication::translate("Orbital", "Güncelleme betiği oluşturulamadı.");
            Q_EMIT updateChanged();
            Q_EMIT toast(m_updateStatus);
        }
#else
        if (qEnvironmentVariable("ORBITAL_PACKAGE") == QLatin1String("deb")) {
            // Installing a .deb needs root: hand it to the desktop's software installer.
            m_updating = false;
            m_updateStatus = QCoreApplication::translate("Orbital", "Kurulum penceresi açıldı; kurduktan sonra Orbital'i yeniden başlat.");
            Q_EMIT updateChanged();
            if (!QDesktopServices::openUrl(QUrl::fromLocalFile(destFile)))
                Q_EMIT toast(QCoreApplication::translate("Orbital", "Paket indirildi: %1 — terminalde: sudo apt install %1").arg(destFile));
            return;
        }
        const QString appImagePath = qEnvironmentVariable("APPIMAGE");
        QFile::setPermissions(destFile, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner |
                                            QFileDevice::ReadGroup | QFileDevice::ExeGroup |
                                            QFileDevice::ReadOther | QFileDevice::ExeOther);

        if (!appImagePath.isEmpty()) {
            QFile::remove(appImagePath);
            if (!QFile::rename(destFile, appImagePath)) {
                QFile::copy(destFile, appImagePath);
                QFile::remove(destFile);
            }
            QFile::setPermissions(appImagePath, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner |
                                                QFileDevice::ReadGroup | QFileDevice::ExeGroup |
                                                QFileDevice::ReadOther | QFileDevice::ExeOther);
            QProcess::startDetached(appImagePath, QStringList());
            QCoreApplication::quit();
            return;
        } else {
            QProcess::startDetached(destFile, QStringList());
            QCoreApplication::quit();
            return;
        }
#endif
    });
#endif
}


QString AppController::modelSettingKey() const
{
    return isNoFolder() ? QStringLiteral("model.chat") : QStringLiteral("model.") + engineId();
}
