#include "monkeybyte/backend/WebFetch.h"

#include "http/HttpClient.h"

#include <glib.h>
#include <algorithm>
#include <cctype>

namespace monkeybyte {

std::expected<WebFetch::Result, std::string> WebFetch::get(const std::string& url) {
    if (!url.starts_with("http://") && !url.starts_with("https://"))
        return std::unexpected("only http:// and https:// URLs are supported");

    OmniNet::HTTP::ClientConfig cfg;
    cfg.user_agent = "daedalus-monkeybyte/" MONKEYBYTE_VERSION;
    cfg.connect_timeout = std::chrono::seconds(10);
    cfg.request_timeout = std::chrono::seconds(10);
    cfg.follow_redirects = false;
    cfg.max_redirect_hops = 5;

    OmniNet::HTTP::ClientRequest req;
    req.method("GET").url(url);

    auto resp = OmniNet::HTTP::Client::get_instance().send_blocking(req, cfg);
    for (int hops = 0; resp && resp->statusCode() >= 300 && resp->statusCode() < 400 && hops < 5; ++hops) {
        std::string location = resp->header("Location");
        if (location.empty())
            break;
        auto* resolved =
            g_uri_resolve_relative(req.url().c_str(), location.c_str(), G_URI_FLAGS_ENCODED, nullptr);
        if (!resolved)
            return std::unexpected("Invalid redirect");
        std::string next = resolved;
        g_free(resolved);
        if (!next.starts_with("http://") && !next.starts_with("https://"))
            return std::unexpected("Unsupported redirect");
        req.url(next);
        resp = OmniNet::HTTP::Client::get_instance().send_blocking(req, cfg);
    }
    if (!resp)
        return std::unexpected(std::string("HTTP error: ") +
                               OmniNet::HTTP::clientErrorName(resp.error()));

    Result result;
    result.status = resp->statusCode();
    result.final_url = req.url();

    result.content_type = resp->header("Content-Type"); // case-insensitive
    const auto semi = result.content_type.find(';');
    if (semi != std::string::npos) result.content_type.resize(semi);
    std::ranges::transform(result.content_type, result.content_type.begin(),
                           [](unsigned char c) { return std::tolower(c); });

    result.body = resp->bodyAsString();
    if (result.body.size() > kMaxBody)
        return std::unexpected("response too large (over 2 MB)");
    return result;
}

} // namespace monkeybyte
