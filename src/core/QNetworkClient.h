// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Http.h"

#include <QNetworkAccessManager>

namespace aam {

// Production IHttpClient over QNetworkAccessManager, using QCoro to co_await the
// reply. Follows safe redirects (GitHub asset + alloder gateway both 30x) and
// applies a per-request transfer timeout.
class QNetworkClient : public IHttpClient {
public:
    QNetworkClient() = default;

    QCoro::Task<Result<HttpResponse>> get(HttpRequest req, std::stop_token token = {}) override;
    QCoro::Task<Result<HttpResponse>> download(HttpRequest req, QString destPath, Progress onProgress = {},
                                               std::stop_token token = {}) override;
    QCoro::Task<Result<HttpResponse>> send(HttpSend what, Progress onProgress = {},
                                           std::stop_token token = {}) override;

private:
    QNetworkAccessManager m_nam;
};

} // namespace aam
