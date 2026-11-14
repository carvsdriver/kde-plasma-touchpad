// Fetches and parses feeds for the dashboard widgets through the touchpad
// daemon (see daemon/FeedFetcher.h).  The daemon resets its connections after
// a suspend; plasmashell's own XMLHttpRequest connections could go bad then
// and stay bad until plasmashell restarted.  Without the daemon (not running,
// or a version without /Feeds) the feed is fetched here instead.
import QtQuick
import org.kde.plasma.workspace.dbus as DBus
import "feed.js" as Feed

QtObject {
    // Call done(items, error) with the feed's items as feed.js gives them
    // ({ title, link, time, source, author }), and "" or why it failed.
    function fetch(url, done) {
        DBus.SessionBus.asyncCall({
            service: "org.kde.plasma.touchpad",
            path: "/Feeds",
            iface: "org.kde.plasma.touchpad.Feeds",
            member: "fetch",
            arguments: [url]
        }, reply => {
            let value = reply.value;
            if (value && value.value !== undefined)
                value = value.value;
            try {
                done(JSON.parse(String(value)), "");
            } catch (e) {
                done([], "unreadable reply from the touchpad service");
            }
        }, reply => {
            const name = reply.error ? reply.error.name : "";
            const missing = ["org.freedesktop.DBus.Error.ServiceUnknown",
                             "org.freedesktop.DBus.Error.NameHasNoOwner",
                             "org.freedesktop.DBus.Error.UnknownObject",
                             "org.freedesktop.DBus.Error.UnknownMethod"];
            if (missing.indexOf(name) >= 0)
                fetchDirectly(url, done);
            else
                done([], reply.error ? reply.error.message : "failed");
        });
    }

    function fetchDirectly(url, done) {
        const xhr = new XMLHttpRequest();
        xhr.onreadystatechange = () => {
            if (xhr.readyState !== XMLHttpRequest.DONE)
                return;
            if (xhr.status === 200)
                done(Feed.parse(xhr.responseXML), "");
            else
                // statusText carries Qt's network error when there is no
                // HTTP status (status 0).
                done([], ("HTTP " + xhr.status + " " + (xhr.statusText || "")).trim());
        };
        xhr.open("GET", url);
        xhr.send();
    }
}
