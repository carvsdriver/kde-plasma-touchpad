#pragma once

#include <QDBusMessage>
#include <QObject>
#include <QString>

class QNetworkAccessManager;

namespace PlasmaTP {

/*
 * FeedFetcher downloads and parses RSS 2.0, RSS 1.0 (RDF) and Atom feeds for
 * the dashboard widgets, on D-Bus at /Feeds (org.kde.plasma.touchpad.Feeds).
 *
 * The widgets used to fetch feeds themselves, with XMLHttpRequest inside
 * plasmashell.  After some suspend/resume cycles plasmashell's connections to
 * a feed's site went bad and every request failed (HTTP 0) until plasmashell
 * restarted, with no way for QML to reset them.  Here the connection cache is
 * cleared on every resume and after a network error, and a request that
 * fails with a network error is tried once more on a fresh connection.
 *
 * Only http and https addresses are fetched.
 */
class FeedFetcher : public QObject
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.kde.plasma.touchpad.Feeds")

public:
    explicit FeedFetcher(QObject *parent = nullptr);

public Q_SLOTS:
    // Fetch the feed at `url` and answer with its items as a JSON array of
    // {"title", "link", "time" (ms since the epoch, 0 if unknown), "source"
    // (the feed's title), "author"}, or with a D-Bus error
    // org.kde.plasma.touchpad.Feeds.Failed saying why.  The answer is sent
    // when the download finishes (a delayed reply).
    Q_SCRIPTABLE QString fetch(const QString &url, const QDBusMessage &message);

private Q_SLOTS:
    void onPrepareForSleep(bool sleeping);

private:
    void get(const QUrl &url, const QDBusMessage &message, bool retried);

    QNetworkAccessManager *m_network;
};

// Parse a feed document into the JSON array that fetch() answers with.
// Exposed for testing.
QString parseFeed(const QByteArray &document);

} // namespace PlasmaTP
