#pragma once

/**
 * @file http.h
 * @brief droplet HTTP/1.1 模块统一对外入口头文件。
 *
 * 聚合公开的类型与接口：HttpMethod / HttpStatus、Uri、HttpRequest / HttpResponse、
 * HttpContext / HttpRouter、HttpServer、HttpConnection / HttpConnectionPool /
 * HttpStreamResponse / HttpTimeouts。
 * 协议解析器（http_parser.h）与服务端会话（http_session.h）作为内部实现下沉于 src/http/。
 */

#include <droplet/http/http.h>
#include <droplet/http/http_connection.h>
#include <droplet/http/http_request.h>
#include <droplet/http/http_response.h>
#include <droplet/http/http_server.h>
#include <droplet/http/router.h>
#include <droplet/http/uri.h>
