#ifndef MAIL_SYSTEM_WEBMAIL_API_AUTH_API_H
#define MAIL_SYSTEM_WEBMAIL_API_AUTH_API_H

// ================================================================
// auth_api — 登录/会话端点（webmail MVP 第一步，kickoff §三）
//
//   GET  /api/health  存活探针（同步、零依赖——DB/存储全挂也必须 200）
//   POST /api/login   登录：AuthService（三协议同口径验密）→ 发 cookie
//   POST /api/logout  注销：删会话 + 清 cookie（幂等，无 cookie 也 200）
//   GET  /api/me      会话自省：未登录 401
// ================================================================

#include "framework/http/http_types.hpp"
#include "mail_system/back/webmail/auth_service.h"
#include "mail_system/back/webmail/session_store.h"

#include <functional>

namespace mail_system::webmail::api {

using Complete = std::function<void(pr::http::HttpResponse)>;

// 健康检查同步；会话操作异步，DB 故障返回 503。
pr::http::HttpResponse health();
void logout(const pr::http::HttpRequest& req, SessionStore& sessions, bool secure_cookie,
            const Complete& complete);
void me(const pr::http::HttpRequest& req, SessionStore& sessions, const Complete& complete);

// 异步端点：认证在 worker 线程跑（bcrypt），完成后经 complete 回吐。
// complete 恰好调用一次；响应写经 exec_ctx_ 串行化。
void login(const pr::http::HttpRequest& req, AuthService& auth, SessionStore& sessions,
           bool secure_cookie, const Complete& complete);

} // namespace mail_system::webmail::api

#endif // MAIL_SYSTEM_WEBMAIL_API_AUTH_API_H
