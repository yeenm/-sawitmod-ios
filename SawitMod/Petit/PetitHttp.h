// ============================================================================
//  PetitHttp.h — iOS 版 HTTP(S) 客户端 + 设备标识读取
// ----------------------------------------------------------------------------
//  安卓版走 JNI 的 HttpURLConnection（Java 侧 trust-all）；iOS 版走
//  NSURLSession + 自定义 delegate（同样容忍自签/CN 不匹配证书，行为与
//  安卓面板 / PC WinHTTP 对齐；防伪仍靠 ES256 签名，不靠 TLS 证书链）。
// ============================================================================
#pragma once

#include <string>

namespace petithttp {

// POST <url>，body 作为 UTF-8 JSON。
// 返回 HTTP 状态码；连接/其它异常返回 -1 并在 err 里给出原因。
int PostJson(const std::string &url, const std::string &body, std::string *out,
             std::string *err);

// GET（授权公告/心跳用得到）
int Get(const std::string &url, std::string *out, std::string *err);

// Keychain 持久设备码（对应安卓 Settings.Secure.ANDROID_ID）
std::string AndroidId();
// 设备信息字段（FINGERPRINT/MODEL/BRAND/DEVICE 等，对应安卓 Build）
std::string BuildField(const char *field);

} // namespace petithttp
