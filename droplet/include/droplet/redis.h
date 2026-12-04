#pragma once

/**
 * @file redis.h
 * @brief droplet 原生协程非阻塞 Redis（RESP2）模块统一对外入口头文件。
 *
 * 直接基于 droplet::Socket / SocketStream / IOManager hook 实现，
 * 零外部 C 库依赖，天然支持高并发协程非阻塞读写。
 */

#include <droplet/redis/redis_client.h>
#include <droplet/redis/redis_error.h>
#include <droplet/redis/redis_pool.h>
#include <droplet/redis/redis_value.h>
