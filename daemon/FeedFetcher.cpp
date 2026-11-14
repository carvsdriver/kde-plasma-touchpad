#include "FeedFetcher.h"

#include <QDBusConnection>
#include <QDateTime>
#include <QDebug>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QXmlStreamReader>

namespace PlasmaTP {

static constexpr const char *ERROR_NAME = "org.kde.plasma.touchpad.Feeds.Failed";
// A request that stops making progress for this long fails.
static constexpr int TRANSFER_TIMEOUT_MS = 20000;
// Feeds are small; anything bigger than this is not one.
static constexpr qint64 MAX_FEED_BYTES = 16 * 1024 * 1024;

// ---------------------------------------------------------------------------
// Parsing.  Mirrors plasmoids/common/feed.js, which the widgets still use when
// the daemon is not running: elements are matched by local name (dc:date is
// "date"), the first matching child counts, and an element's text is its own
// text and CDATA (not its children's), with white space collapsed.

namespace {

struct Item {
    QString title;
    QString link;
    bool linkSeen = false;
    QString guid;
    QString time;       // published / pubDate / dc:date
    QString updated;    // Atom fallback for time
    QString author;
};

QString ownText(QXmlStreamReader &r)
{
    return r.readElementText(QXmlStreamReader::SkipChildElements).simplified();
}

void setOnce(QString &field, const QString &value)
{
    if (field.isEmpty())
        field = value;
}

// RFC 822 zone names Qt doesn't read, as offsets.
QString withNumericZone(const QString &value)
{
    static const QList<std::pair<const char *, const char *>> zones = {
        {"EST", "-0500"}, {"EDT", "-0400"}, {"CST", "-0600"}, {"CDT", "-0500"},
        {"MST", "-0700"}, {"MDT", "-0600"}, {"PST", "-0800"}, {"PDT", "-0700"},
        {"GMT", "+0000"}, {"UTC", "+0000"}, {"UT", "+0000"}, {"Z", "+0000"},
    };
    for (const auto &[name, offset] : zones) {
        const QString suffix = QLatin1Char(' ') + QLatin1String(name);
        if (value.endsWith(suffix))
            return value.left(value.size() - suffix.size() + 1) + QLatin1String(offset);
    }
    return value;
}

qint64 parseTime(const QString &value)
{
    if (value.isEmpty())
        return 0;
    QDateTime t = QDateTime::fromString(value, Qt::RFC2822Date);
    if (!t.isValid())
        t = QDateTime::fromString(withNumericZone(value), Qt::RFC2822Date);
    if (!t.isValid())
        t = QDateTime::fromString(value, Qt::ISODateWithMs);
    if (!t.isValid())
        t = QDateTime::fromString(value, Qt::ISODate);
    return t.isValid() ? t.toMSecsSinceEpoch() : 0;
}

Item readAtomEntry(QXmlStreamReader &r)
{
    Item item;
    QString firstLink;
    while (r.readNextStartElement()) {
        const auto name = r.name();
        if (name == u"title") {
            setOnce(item.title, ownText(r));
        } else if (name == u"link") {
            const auto rel = r.attributes().value(QLatin1String("rel"));
            const QString href = r.attributes().value(QLatin1String("href")).toString();
            if (firstLink.isEmpty())
                firstLink = href;
            if (!item.linkSeen && (rel.isEmpty() || rel == u"alternate")) {
                item.link = href;
                item.linkSeen = true;
            }
            r.skipCurrentElement();
        } else if (name == u"published") {
            setOnce(item.time, ownText(r));
        } else if (name == u"updated") {
            setOnce(item.updated, ownText(r));
        } else if (name == u"author" && item.author.isEmpty()) {
            while (r.readNextStartElement()) {
                if (r.name() == u"name")
                    setOnce(item.author, ownText(r));
                else
                    r.skipCurrentElement();
            }
        } else {
            r.skipCurrentElement();
        }
    }
    if (!item.linkSeen)
        item.link = firstLink;
    if (item.time.isEmpty())
        item.time = item.updated;
    return item;
}

Item readRssItem(QXmlStreamReader &r)
{
    Item item;
    QString creator;
    QString author;
    while (r.readNextStartElement()) {
        const auto name = r.name();
        if (name == u"title") {
            setOnce(item.title, ownText(r));
        } else if (name == u"link" && !item.linkSeen) {
            // The first <link> only, as feed.js: an <atom:link> before the
            // real one leaves the link empty and the guid is used.
            item.link = ownText(r);
            item.linkSeen = true;
        } else if (name == u"guid") {
            setOnce(item.guid, ownText(r));
        } else if (name == u"pubDate") {
            setOnce(item.time, ownText(r));
        } else if (name == u"date") {
            // dc:date, used when there is no pubDate.
            setOnce(item.updated, ownText(r));
        } else if (name == u"creator") {
            setOnce(creator, ownText(r));
        } else if (name == u"author") {
            setOnce(author, ownText(r));
        } else {
            r.skipCurrentElement();
        }
    }
    if (item.link.isEmpty())
        item.link = item.guid;
    if (item.time.isEmpty())
        item.time = item.updated;
    item.author = !creator.isEmpty() ? creator : author;
    return item;
}

} // namespace

QString parseFeed(const QByteArray &document)
{
    QXmlStreamReader r(document);
    QList<Item> items;
    QString source;

    if (r.readNextStartElement()) {
        const QString kind = r.name().toString();
        if (kind == QLatin1String("feed")) {
            while (r.readNextStartElement()) {
                if (r.name() == u"title")
                    setOnce(source, ownText(r));
                else if (r.name() == u"entry")
                    items.append(readAtomEntry(r));
                else
                    r.skipCurrentElement();
            }
        } else if (kind == QLatin1String("rss") || kind == QLatin1String("RDF")) {
            bool channelSeen = false;
            while (r.readNextStartElement()) {
                if (r.name() == u"channel" && !channelSeen) {
                    channelSeen = true;
                    // RSS 2.0 puts items in <channel>, RSS 1.0 beside it.
                    while (r.readNextStartElement()) {
                        if (r.name() == u"title")
                            setOnce(source, ownText(r));
                        else if (r.name() == u"item")
                            items.append(readRssItem(r));
                        else
                            r.skipCurrentElement();
                    }
                } else if (r.name() == u"item") {
                    items.append(readRssItem(r));
                } else {
                    r.skipCurrentElement();
                }
            }
        }
    }
    // A feed cut short or malformed part-way keeps the items read before it.
    if (r.hasError())
        qDebug() << "FeedFetcher: feed XML error at line" << r.lineNumber() << r.errorString();

    static const QRegularExpression web(QStringLiteral("^https?://"));
    QJsonArray out;
    for (const Item &item : std::as_const(items)) {
        if (item.title.isEmpty() || !web.match(item.link).hasMatch())
            continue;
        out.append(QJsonObject{
            {QStringLiteral("title"), item.title},
            {QStringLiteral("link"), item.link},
            {QStringLiteral("time"), double(parseTime(item.time))},
            {QStringLiteral("source"), source},
            {QStringLiteral("author"), item.author},
        });
    }
    return QString::fromUtf8(QJsonDocument(out).toJson(QJsonDocument::Compact));
}

// ---------------------------------------------------------------------------
// Fetching.

FeedFetcher::FeedFetcher(QObject *parent)
    : QObject(parent)
    , m_network(new QNetworkAccessManager(this))
{
    m_network->setRedirectPolicy(QNetworkRequest::NoLessSafeRedirectPolicy);
    m_network->setTransferTimeout(TRANSFER_TIMEOUT_MS);

    // The org.kde.plasma.touchpad service name is registered by WindowMover.
    if (!QDBusConnection::sessionBus().registerObject(QStringLiteral("/Feeds"), this,
                                                      QDBusConnection::ExportScriptableSlots))
        qWarning() << "FeedFetcher: could not register DBus object /Feeds";

    // Connections open across a suspend may be dead without knowing it.
    if (!QDBusConnection::systemBus().connect(
            QStringLiteral("org.freedesktop.login1"), QStringLiteral("/org/freedesktop/login1"),
            QStringLiteral("org.freedesktop.login1.Manager"), QStringLiteral("PrepareForSleep"),
            this, SLOT(onPrepareForSleep(bool))))
        qWarning() << "FeedFetcher: cannot watch for resume; connections are only reset after errors";
}

void FeedFetcher::onPrepareForSleep(bool sleeping)
{
    if (sleeping)
        return;
    qDebug() << "FeedFetcher: resumed; dropping open connections";
    m_network->clearConnectionCache();
}

QString FeedFetcher::fetch(const QString &url, const QDBusMessage &message)
{
    message.setDelayedReply(true);
    const QUrl target(url);
    if (!target.isValid() || (target.scheme() != QLatin1String("http") && target.scheme() != QLatin1String("https"))) {
        QDBusConnection::sessionBus().send(message.createErrorReply(
            QLatin1String(ERROR_NAME), QStringLiteral("not an http(s) address: %1").arg(url)));
        return {};
    }
    get(target, message, false);
    return {};
}

void FeedFetcher::get(const QUrl &url, const QDBusMessage &message, bool retried)
{
    QNetworkReply *reply = m_network->get(QNetworkRequest(url));
    connect(reply, &QNetworkReply::downloadProgress, reply, [reply](qint64 received, qint64) {
        if (received > MAX_FEED_BYTES)
            reply->abort();
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, url, message, retried]() {
        reply->deleteLater();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto fail = [&message](const QString &why) {
            QDBusConnection::sessionBus().send(message.createErrorReply(QLatin1String(ERROR_NAME), why));
        };

        // No HTTP answer at all: the connection, DNS or TLS failed.  Drop
        // pooled connections (one may be dead) and try once more.
        if (status == 0) {
            qWarning() << "FeedFetcher:" << url.toString() << reply->errorString()
                       << (retried ? "- giving up" : "- retrying on a new connection");
            m_network->clearConnectionCache();
            if (!retried)
                get(url, message, true);
            else
                fail(reply->errorString());
            return;
        }
        if (status != 200) {
            fail(QStringLiteral("HTTP %1").arg(status));
            return;
        }
        QDBusConnection::sessionBus().send(message.createReply(parseFeed(reply->readAll())));
    });
}

} // namespace PlasmaTP
