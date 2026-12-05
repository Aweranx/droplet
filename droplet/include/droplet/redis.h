#ifndef DROPLET_REDIS_H_
#define DROPLET_REDIS_H_

// Redis 模块统一公开入口（原生 RESP2 协议，基于 SocketStream + IOManager 协程非阻塞 I/O）
#include <droplet/redis/client.h>
#include <droplet/redis/connection.h>
#include <droplet/redis/error.h>
#include <droplet/redis/value.h>

#endif  // DROPLET_REDIS_H_
