#include <droplet/http/router.h>

#include "http/http_session.h"

#include "http/http_session.h"

#include <mutex>
#include <utility>

namespace droplet::http {

HttpContext::HttpContext(HttpRequest::ptr request, HttpResponse::ptr response,
                         HttpSession::ptr session)
    : request_(std::move(request)),
      response_(std::move(response)),
      session_(std::move(session)) {}

std::string HttpContext::param(std::string_view key,
                               std::string default_value) const {
  const auto it = params_.find(std::string(key));
  return it == params_.end() ? std::move(default_value) : it->second;
}

void HttpContext::set(std::string key, std::any value) {
  values_.insert_or_assign(std::move(key), std::move(value));
}

void HttpContext::status(HttpStatus code) noexcept {
  if (response_) {
    response_->setStatus(code);
  }
}

void HttpContext::text(HttpStatus code, std::string body) {
  if (!response_) {
    return;
  }
  response_->setStatus(code);
  response_->setHeader("Content-Type", "text/plain; charset=utf-8");
  response_->setBody(std::move(body));
}

void HttpContext::json(HttpStatus code, std::string body) {
  if (!response_) {
    return;
  }
  response_->setStatus(code);
  response_->setHeader("Content-Type", "application/json; charset=utf-8");
  response_->setBody(std::move(body));
}

bool HttpContext::startStream(HttpStatus code, std::string_view content_type,
                              const HttpMap& extra_headers) {
  if (stream_started_ || !response_ || !session_) {
    return false;
  }
  response_->setStatus(code);
  if (!content_type.empty()) {
    response_->setHeader("Content-Type", std::string(content_type));
  }
  response_->setHeader("Transfer-Encoding", "chunked");
  response_->setHeader("Cache-Control", "no-cache");
  response_->delHeader("Content-Length");
  for (const auto& [k, v] : extra_headers) {
    response_->setHeader(k, v);
  }

  stream_started_ = true;
  response_written_ = true;
  return session_->sendResponseHeader(*response_);
}

bool HttpContext::writeChunk(std::string_view data) {
  if (!stream_started_ || stream_finished_ || !session_) {
    return false;
  }
  return session_->writeChunk(data);
}

bool HttpContext::writeSseData(std::string_view payload) {
  std::string frame;
  frame.reserve(payload.size() + 8);
  frame.append("data: ").append(payload).append("\n\n");
  return writeChunk(frame);
}

bool HttpContext::finishStream() {
  if (!stream_started_ || stream_finished_ || !session_) {
    return false;
  }
  stream_finished_ = true;
  return session_->finishChunked();
}

void HttpContext::next() {
  while (!aborted_ && chain_index_ < chain_.size()) {
    const std::size_t idx = chain_index_++;
    if (chain_[idx]) {
      chain_[idx](*this);
      return;
    }
  }
}

std::vector<std::string> HttpRouter::SplitPath(std::string_view path) {
  std::vector<std::string> segments;
  std::size_t pos = 0;
  while (pos < path.size()) {
    while (pos < path.size() && path[pos] == '/') {
      ++pos;
    }
    if (pos >= path.size()) {
      break;
    }
    const std::size_t end = path.find('/', pos);
    if (end == std::string_view::npos) {
      segments.emplace_back(path.substr(pos));
      break;
    }
    segments.emplace_back(path.substr(pos, end - pos));
    pos = end + 1;
  }
  return segments;
}

bool HttpRouter::MatchRoute(
    const Route& route, const std::vector<std::string>& path_segments,
    std::unordered_map<std::string, std::string>& params) {
  params.clear();
  if (!route.has_wildcard && route.segments.size() != path_segments.size()) {
    return false;
  }
  if (route.has_wildcard && path_segments.size() + 1 < route.segments.size()) {
    return false;
  }

  for (std::size_t i = 0; i < route.segments.size(); ++i) {
    const std::string& seg = route.segments[i];
    if (seg == "*") {
      // 前缀通配符匹配剩余路径
      return true;
    }
    if (i >= path_segments.size()) {
      return false;
    }
    if (!seg.empty() && seg.front() == ':') {
      params.emplace(seg.substr(1), path_segments[i]);
    } else if (seg != path_segments[i]) {
      return false;
    }
  }
  return true;
}

void HttpRouter::use(Middleware middleware) {
  if (!middleware) {
    return;
  }
  std::unique_lock lock(mutex_);
  middlewares_.push_back(std::move(middleware));
}

void HttpRouter::handle(HttpMethod method, std::string pattern,
                        Handler handler) {
  if (!handler) {
    return;
  }
  Route route;
  route.method = method;
  route.segments = SplitPath(pattern);
  route.has_wildcard = !route.segments.empty() && route.segments.back() == "*";
  route.pattern = std::move(pattern);
  route.handler = std::move(handler);

  std::unique_lock lock(mutex_);
  routes_.push_back(std::move(route));
}

void HttpRouter::any(std::string pattern, Handler handler) {
  handle(HttpMethod::INVALID_METHOD, std::move(pattern), std::move(handler));
}

void HttpRouter::get(std::string pattern, Handler handler) {
  handle(HttpMethod::GET, std::move(pattern), std::move(handler));
}

void HttpRouter::post(std::string pattern, Handler handler) {
  handle(HttpMethod::POST, std::move(pattern), std::move(handler));
}

void HttpRouter::put(std::string pattern, Handler handler) {
  handle(HttpMethod::PUT, std::move(pattern), std::move(handler));
}

void HttpRouter::del(std::string pattern, Handler handler) {
  handle(HttpMethod::DELETE, std::move(pattern), std::move(handler));
}

void HttpRouter::setNotFoundHandler(Handler handler) {
  std::unique_lock lock(mutex_);
  not_found_handler_ = std::move(handler);
}

bool HttpRouter::hasRoutes() const {
  std::shared_lock lock(mutex_);
  return !routes_.empty() || !middlewares_.empty();
}

void HttpRouter::dispatch(HttpContext& ctx) const {
  std::vector<Handler> chain;
  Handler matched_handler;
  std::unordered_map<std::string, std::string> params;

  const HttpMethod req_method = ctx.request()->getMethod();
  const auto path_segments = SplitPath(ctx.request()->getPath());

  {
    std::shared_lock lock(mutex_);
    chain = middlewares_;
    for (const auto& route : routes_) {
      if (route.method != HttpMethod::INVALID_METHOD &&
          route.method != req_method) {
        continue;
      }
      if (MatchRoute(route, path_segments, params)) {
        matched_handler = route.handler;
        break;
      }
    }
    if (!matched_handler) {
      matched_handler = not_found_handler_;
    }
  }

  ctx.setParams(std::move(params));
  if (matched_handler) {
    chain.push_back(std::move(matched_handler));
  } else {
    chain.emplace_back([](HttpContext& c) {
      c.text(HttpStatus::NOT_FOUND, "404 Not Found");
    });
  }
  ctx.setChain(std::move(chain));
  ctx.next();
}

}  // namespace droplet::http
