/*
 * morfMonitor
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "morfmonitor/VersionMonitor.h"

#include "morfupdate/UpdateChecker.h"
#include "morfupdate/ReleaseInfo.h"
#include "morfupdate/Version.h"

#include <QDir>
#include <QFile>
#include <QSaveFile>
#include <QJsonObject>
#include <QJsonDocument>
#include <QJsonArray>
#include <QDateTime>
#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QUrl>

namespace morfmonitor {

namespace {
qint64 nowMs() { return QDateTime::currentMSecsSinceEpoch(); }

// Apres un echec (reseau coupe, limite GitHub), reessayer au bout de quelques minutes
// et non apres le TTL complet (6 h) : sinon un incident passager laisse l'onglet
// « Verification impossible » pendant des heures.
constexpr qint64 kRetryAfterFailureMs = 5 * 60 * 1000;
}

VersionMonitor::VersionMonitor(QString stateDir, int ttlMs, QObject* parent)
    : QObject(parent), m_stateDir(std::move(stateDir)), m_ttlMs(ttlMs) {
    load();
}

void VersionMonitor::setTargets(const QVector<Target>& targets) {
    m_targets.clear();
    for (const Target& t : targets)
        if (!t.repo.isEmpty())           // sans dépôt : aucune vérification distante
            m_targets.push_back(t);
}

void VersionMonitor::checkNow(bool force) {
    const qint64 now = nowMs();
    for (const Target& t : m_targets) {
        const Entry cached = m_entries.value(t.label);
        const bool never   = cached.lastCheckMs == 0;
        const qint64 ttl   = cached.error.isEmpty() ? m_ttlMs : kRetryAfterFailureMs;
        const bool expired = (now - cached.lastCheckMs) > ttl;
        if (!force && !never && !expired)
            continue;
        startCheck(t);
    }
}

void VersionMonitor::startCheck(const Target& target) {
    if (m_inFlight.contains(target.label))
        return;
    // morfPackages sert d'index : sa « latest » GitHub est un livrable d'un autre
    // projet (ex. morfphoto-v0.9.9), jamais la version de l'outil. Même une
    // ancienne morfsystem.json sans release=semver_tags doit passer par les tags.
    const bool packagesIndex =
        target.repo.compare(QLatin1String("morfPackages"), Qt::CaseInsensitive) == 0;
    if (packagesIndex || target.releaseMode == QLatin1String("semver_tags"))
        startSemverTags(target);
    else
        startGithubLatest(target);
}

void VersionMonitor::startGithubLatest(const Target& target) {
    const QString label = target.label;
    m_inFlight.insert(label);

    morfupdate::morfUpdateConfig cfg;
    cfg.owner              = target.owner.isEmpty() ? QStringLiteral("morfredus") : target.owner;
    cfg.repo               = target.repo;
    cfg.currentVersion     = QStringLiteral("0.0.0");
    cfg.includePrereleases = false;

    auto* checker = new morfupdate::UpdateChecker(cfg, this);

    // updateAvailable et upToDate portent tous deux la ReleaseInfo : dans les deux
    // cas on ne retient que la dernière release publiée (la comparaison à la
    // version EXÉCUTÉE se fait ailleurs, avec la vraie version du beacon).
    auto onLatest = [this, label, checker](const morfupdate::ReleaseInfo& info) {
        Entry& e = m_entries[label];
        e.latest        = info.version.toString();
        e.latestTag     = info.tag;
        e.url           = info.htmlUrl.toString();
        e.publishedAt   = info.publishedAt;
        e.lastCheckMs   = nowMs();
        e.lastSuccessMs = e.lastCheckMs;
        e.error.clear();
        // owner/repo mémorisés pour l'affichage même hors config rechargée.
        e.owner = checker->property("mu_owner").toString();
        e.repo  = checker->property("mu_repo").toString();
        m_inFlight.remove(label);
        checker->deleteLater();
        save();
    };
    connect(checker, &morfupdate::UpdateChecker::updateAvailable, this, onLatest);
    connect(checker, &morfupdate::UpdateChecker::upToDate,        this, onLatest);
    connect(checker, &morfupdate::UpdateChecker::checkFailed, this,
            [this, label, checker](const QString& err) {
        // Un échec NE DÉTRUIT PAS la dernière info connue : on garde `latest` et
        // `lastSuccessMs`, on note seulement l'échec courant et sa date.
        Entry& e = m_entries[label];
        e.lastCheckMs = nowMs();
        e.error       = err;
        m_inFlight.remove(label);
        checker->deleteLater();
        save();
    });

    // On range owner/repo sur l'objet pour les récupérer au succès (l'entrée peut
    // ne pas encore exister dans m_entries).
    checker->setProperty("mu_owner", cfg.owner);
    checker->setProperty("mu_repo",  cfg.repo);
    checker->checkForUpdates();
}

void VersionMonitor::startSemverTags(const Target& target) {
    // Prefixe tags/v : ignore morfphoto-v… que /tags?per_page=100 renverrait en
    // premier (les plus recents), au point de masquer v0.6.5 de l'outil.
    const QString label = target.label;
    m_inFlight.insert(label);
    const QString owner = target.owner.isEmpty() ? QStringLiteral("morfredus") : target.owner;
    const QUrl url(QStringLiteral("https://api.github.com/repos/%1/%2/git/matching-refs/tags/v")
                       .arg(owner, target.repo));
    auto* nam = new QNetworkAccessManager(this);
    QNetworkRequest req(url);
    req.setRawHeader("Accept", "application/vnd.github+json");
    req.setRawHeader("X-GitHub-Api-Version", "2022-11-28");
    req.setRawHeader("User-Agent", "morfMonitor-version");
    req.setTransferTimeout(10000);   // un GitHub muet ne doit pas laisser la verification en vol indefiniment
    QNetworkReply* reply = nam->get(req);
    connect(reply, &QNetworkReply::finished, this, [this, label, owner, repo = target.repo, nam, reply]() {
        reply->deleteLater();
        nam->deleteLater();
        Entry& e = m_entries[label];
        e.owner = owner;
        e.repo = repo;
        e.lastCheckMs = nowMs();
        const auto fail = [&](const QString& err) {
            e.error = err;
            m_inFlight.remove(label);
            save();
        };
        if (reply->error() != QNetworkReply::NoError) {
            fail(QStringLiteral("Erreur reseau : %1").arg(reply->errorString()));
            return;
        }
        const QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
        if (!doc.isArray()) {
            fail(QStringLiteral("liste de tags GitHub illisible"));
            return;
        }
        const QRegularExpression semver(QStringLiteral(R"(^v\d+\.\d+\.\d+$)"));
        using morfupdate::Version;
        Version best;
        QString bestTag;
        for (const QJsonValue& v : doc.array()) {
            QString name = v.toObject().value(QStringLiteral("ref")).toString();
            if (name.startsWith(QLatin1String("refs/tags/")))
                name = name.mid(10);
            if (!semver.match(name).hasMatch())
                continue;
            const Version parsed = Version::parse(name);
            if (!parsed.valid || !parsed.pre.isEmpty())
                continue;
            if (!best.valid || parsed.compare(best) > 0) {
                best = parsed;
                bestTag = name;
            }
        }
        if (!best.valid) {
            fail(QStringLiteral("aucun tag vX.Y.Z pour cet outil"));
            return;
        }
        e.latest = best.toString();
        e.latestTag = bestTag;
        e.url = QStringLiteral("https://github.com/%1/%2/releases/tag/%3")
                    .arg(owner, repo, bestTag);
        e.lastSuccessMs = e.lastCheckMs;
        e.error.clear();
        m_inFlight.remove(label);
        save();
    });
}

QJsonArray VersionMonitor::toJson(const QHash<QString, Running>& runningByApp) const {
    using morfupdate::Version;
    QJsonArray arr;
    for (const Target& t : m_targets) {
        const Entry e = m_entries.value(t.label);
        const QString joinApp = t.app.isEmpty() ? t.label : t.app;
        const Running run = runningByApp.value(joinApp);
        const QString running = run.version;
        const bool runningKnown = !running.isEmpty() && Version::parse(running).valid;
        const bool hasLatest = !e.latest.isEmpty();

        QString state;
        if (!hasLatest) {
            // Jamais de release obtenue : « non vérifié » tant qu'aucune tentative,
            // sinon « Vérification impossible ». Jamais « à jour » hors ligne.
            state = (e.lastCheckMs == 0) ? QStringLiteral("-")
                                         : QStringLiteral("Vérification impossible");
        } else if (!runningKnown) {
            state = QStringLiteral("Version inconnue");
        } else {
            const int c = Version::parse(running).compare(Version::parse(e.latest));
            state = (c < 0) ? QStringLiteral("Mise à jour disponible")
                  : (c > 0) ? QStringLiteral("Version locale plus récente")
                            : QStringLiteral("À jour");
        }
        // Échec courant alors qu'on avait déjà une release : résultat « périmé »,
        // à signaler (l'état reste calculé sur la dernière release connue).
        const bool stale = !e.error.isEmpty() && e.lastSuccessMs > 0;

        QJsonObject o;
        o["service"]        = t.label;
        o["project"]        = t.repo;
        o["repo"]           = t.repo;
        o["owner"]          = t.owner.isEmpty() ? QStringLiteral("morfredus") : t.owner;
        o["running"]        = running.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(running);
        o["running_host"]   = run.host.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(run.host);
        o["latest"]         = hasLatest ? QJsonValue(e.latest) : QJsonValue(QJsonValue::Null);
        o["latest_tag"]     = e.latestTag;
        o["url"]            = e.url;
        o["published_at"]   = e.publishedAt;
        o["state"]          = state;
        o["last_check_s"]   = static_cast<double>(e.lastCheckMs / 1000);
        o["last_success_s"] = static_cast<double>(e.lastSuccessMs / 1000);
        o["error"]          = e.error.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(e.error);
        o["stale"]          = stale;
        o["group"]          = t.group.isEmpty() ? QStringLiteral("service") : t.group;
        o["updatable"]      = t.updatable;
        o["vendored"]       = t.vendored;
        if (!t.kind.isEmpty())
            o["kind"] = t.kind;
        arr.append(o);
    }
    return arr;
}

// --- Persistance : le dernier résultat survit au redémarrage (affichage immédiat
//     à l'ouverture, sans requête). -------------------------------------------

QString versionsFile(const QString& dir) { return QDir(dir).filePath(QStringLiteral("versions.json")); }

void VersionMonitor::save() const {
    if (m_stateDir.isEmpty())
        return;
    QDir().mkpath(m_stateDir);
    QJsonObject root;
    for (auto it = m_entries.constBegin(); it != m_entries.constEnd(); ++it) {
        const Entry& e = it.value();
        root[it.key()] = QJsonObject{
            {"owner", e.owner}, {"repo", e.repo},
            {"latest", e.latest}, {"latest_tag", e.latestTag},
            {"url", e.url}, {"published_at", e.publishedAt},
            {"last_check_ms", static_cast<double>(e.lastCheckMs)},
            {"last_success_ms", static_cast<double>(e.lastSuccessMs)},
            {"error", e.error},
        };
    }
    // QSaveFile : ecriture dans un fichier temporaire puis renommage atomique. Un disque
    // plein ou un arret en plein write laisse l'ancien versions.json intact au lieu
    // d'un fichier tronque relu comme vide au demarrage suivant.
    QSaveFile f(versionsFile(m_stateDir));
    if (!f.open(QIODevice::WriteOnly))
        return;
    f.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    f.commit();
}

void VersionMonitor::load() {
    QFile f(versionsFile(m_stateDir));
    if (!f.open(QIODevice::ReadOnly))
        return;
    const QJsonObject root = QJsonDocument::fromJson(f.readAll()).object();
    for (auto it = root.constBegin(); it != root.constEnd(); ++it) {
        const QJsonObject o = it.value().toObject();
        Entry e;
        e.owner         = o.value("owner").toString();
        e.repo          = o.value("repo").toString();
        e.latest        = o.value("latest").toString();
        e.latestTag     = o.value("latest_tag").toString();
        e.url           = o.value("url").toString();
        e.publishedAt   = o.value("published_at").toString();
        e.lastCheckMs   = static_cast<qint64>(o.value("last_check_ms").toDouble());
        e.lastSuccessMs = static_cast<qint64>(o.value("last_success_ms").toDouble());
        e.error         = o.value("error").toString();
        m_entries.insert(it.key(), e);
    }
}

} // namespace morfmonitor
