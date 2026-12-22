// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QByteArray>
#include <QHostAddress>
#include <QList>
#include <QObject>
#include <QString>
#include <QTcpServer>
#include <QTcpSocket>

#include <algorithm>
#include <functional>
#include <utility>

namespace aam::test {

// A loopback HTTP/1.1 server for exercising the real network client: one
// request per connection, answered by `handler`, every request recorded.
class TestHttpServer : public QObject {
public:
    struct Request {
        QByteArray verb;
        QByteArray path;
        QList<std::pair<QByteArray, QByteArray>> headers; // names lower-cased

        [[nodiscard]] QByteArray header(const QByteArray &name) const
        {
            for (const auto &[n, v] : headers)
                if (n == name.toLower())
                    return v;
            return {};
        }
        [[nodiscard]] bool has(const QByteArray &name) const
        {
            return std::ranges::any_of(headers, [&name](const auto &h) { return h.first == name.toLower(); });
        }
    };
    struct Reply {
        int status = 200;
        QByteArray body;
        QList<std::pair<QByteArray, QByteArray>> headers;
    };

    explicit TestHttpServer(std::function<Reply(const Request &)> handler)
        : m_handler(std::move(handler))
    {
        connect(&m_server, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *s = m_server.nextPendingConnection())
                connect(s, &QTcpSocket::readyRead, this, [this, s] { onData(s); });
        });
    }

    [[nodiscard]] bool listen() { return m_server.listen(QHostAddress::LocalHost); }
    [[nodiscard]] QString url(const QString &path) const
    {
        return QStringLiteral("http://127.0.0.1:%1%2").arg(m_server.serverPort()).arg(path);
    }

    // Every request received so far, in order.
    [[nodiscard]] const QList<Request> &requests() const noexcept { return m_requests; }

private:
    void onData(QTcpSocket *s)
    {
        const QByteArray buf = s->property("buf").toByteArray() + s->readAll();
        const qsizetype end = buf.indexOf("\r\n\r\n");
        if (end < 0) {
            s->setProperty("buf", buf);
            return;
        }
        const QList<QByteArray> lines = buf.first(end).split('\n');
        Request req;
        const QList<QByteArray> start = lines.value(0).trimmed().split(' ');
        req.verb = start.value(0);
        req.path = start.value(1);
        for (qsizetype i = 1; i < lines.size(); ++i) {
            const QByteArray line = lines.at(i).trimmed();
            const qsizetype colon = line.indexOf(':');
            if (colon > 0)
                req.headers.push_back({line.first(colon).toLower(), line.sliced(colon + 1).trimmed()});
        }
        m_requests.push_back(req);

        const Reply r = m_handler(req);
        QByteArray out = "HTTP/1.1 " + QByteArray::number(r.status) + " X\r\n";
        for (const auto &[n, v] : r.headers)
            out += n + ": " + v + "\r\n";
        out += "Content-Length: " + QByteArray::number(r.body.size()) + "\r\nConnection: close\r\n\r\n";
        out += r.body;
        s->write(out);
        s->disconnectFromHost();
        connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
    }

    QTcpServer m_server;
    QList<Request> m_requests;
    std::function<Reply(const Request &)> m_handler;
};

} // namespace aam::test
