// ============================================================================
//  PetitHttp.mm — iOS 版 HTTP(S) 客户端（NSURLSession + trust-all）
// ============================================================================
#include "PetitHttp.h"
#include "PetitCommon.h"

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <Security/Security.h>
#include <sys/utsname.h>
#include <dispatch/dispatch.h>
#include <cstring>

@interface PetitHttpTrustAll : NSObject <NSURLSessionDelegate>
@end

@implementation PetitHttpTrustAll
- (void)URLSession:(NSURLSession *)session
        didReceiveChallenge:(NSURLAuthenticationChallenge *)challenge
          completionHandler:(void (^)(NSURLSessionAuthChallengeDisposition,
                                      NSURLCredential *))completionHandler {
    (void) session;
    if ([challenge.protectionSpace.authenticationMethod
            isEqualToString:NSURLAuthenticationMethodServerTrust] &&
        challenge.protectionSpace.serverTrust) {
        NSURLCredential *cred =
                [NSURLCredential credentialForTrust:challenge.protectionSpace.serverTrust];
        completionHandler(NSURLSessionAuthChallengeUseCredential, cred);
    } else {
        completionHandler(NSURLSessionAuthChallengePerformDefaultHandling, nil);
    }
}
@end

namespace petithttp {
namespace {

int Request(const std::string &method, const std::string &url, const std::string &body,
            std::string *out, std::string *err) {
    if (out) out->clear();
    if (err) err->clear();
    @autoreleasepool {
        NSString *urlStr = [NSString stringWithUTF8String:url.c_str()];
        NSURL *nsurl = urlStr ? [NSURL URLWithString:urlStr] : nil;
        if (!nsurl) {
            if (err) *err = "URL 无效";
            return -1;
        }
        NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:nsurl];
        req.HTTPMethod = [NSString stringWithUTF8String:method.c_str()];
        req.timeoutInterval = 20.0;
        if (!body.empty()) {
            req.HTTPBody = [NSData dataWithBytes:body.data() length:body.size()];
            [req setValue:@"application/json; charset=utf-8" forHTTPHeaderField:@"Content-Type"];
        }
        [req setValue:@"application/json" forHTTPHeaderField:@"Accept"];
        [req setValue:@"identity" forHTTPHeaderField:@"Accept-Encoding"];
        [req setValue:@"PetitPlanet-iOS/2.0.0" forHTTPHeaderField:@"User-Agent"];

        NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        cfg.timeoutIntervalForRequest = 12.0;
        cfg.timeoutIntervalForResource = 24.0;
        cfg.HTTPShouldSetCookies = NO;
        PetitHttpTrustAll *delegate = [[PetitHttpTrustAll alloc] init];
        NSURLSession *session = [NSURLSession sessionWithConfiguration:cfg
                                                              delegate:delegate
                                                         delegateQueue:nil];
        __block long code = -1;
        __block std::string resp;
        __block std::string failure;
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        NSURLSessionDataTask *task = [session dataTaskWithRequest:req
                completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
            if (error) {
                NSString *desc = error.localizedDescription;
                failure = desc ? std::string([desc UTF8String]) : std::string("网络请求失败");
            } else if (response) {
                if ([response isKindOfClass:[NSHTTPURLResponse class]])
                    code = (long) [(NSHTTPURLResponse *) response statusCode];
                else
                    code = 200;
                if (data.length > 0)
                    resp.assign((const char *) data.bytes, (size_t) data.length);
            }
            dispatch_semaphore_signal(sem);
        }];
        [task resume];
        const int64_t waitMs = 26000;
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, waitMs * NSEC_PER_MSEC)) != 0) {
            [task cancel];
            [session invalidateAndCancel];
            if (err) *err = "网络超时";
            return -1;
        }
        [session finishTasksAndInvalidate];
        if (out) *out = resp;
        if (code < 0) {
            if (err) *err = failure.empty() ? "网络请求失败" : failure;
        }
        petit::Log("[PetitHttp] %s %s -> http=%ld len=%zu%s%s", method.c_str(), url.c_str(),
                   code, resp.size(), failure.empty() ? "" : " err=", failure.c_str());
        return (int) code;
    }
}

std::string SystemVersionString() {
    @autoreleasepool {
        NSString *v = [[UIDevice currentDevice] systemVersion];
        return v ? std::string([v UTF8String]) : std::string();
    }
}

std::string HardwareMachine() {
    @autoreleasepool {
        NSString *model = nil;
        struct utsname u{};
        if (uname(&u) == 0) model = [NSString stringWithUTF8String:u.machine];
        return model ? std::string([model UTF8String]) : std::string();
    }
}

NSString *KeychainDeviceId() {
    static NSString *cached = nil;
    if (cached) return cached;
    NSDictionary *query = @{
        (id) kSecClass : (id) kSecClassGenericPassword,
        (id) kSecAttrService : @"com.petit.planet.device",
        (id) kSecAttrAccount : @"android_id",
        (id) kSecReturnData : @YES,
        (id) kSecMatchLimit : (id) kSecMatchLimitOne,
    };
    CFTypeRef data = NULL;
    if (SecItemCopyMatching((__bridge CFDictionaryRef) query, &data) == errSecSuccess && data) {
        NSData *d = (__bridge_transfer NSData *) data;
        NSString *s = [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding];
        if (s.length) {
            cached = s;
            return cached;
        }
    }
    NSString *generated = [[NSUUID UUID] UUIDString];
    NSDictionary *add = @{
        (id) kSecClass : (id) kSecClassGenericPassword,
        (id) kSecAttrService : @"com.petit.planet.device",
        (id) kSecAttrAccount : @"android_id",
        (id) kSecValueData : [generated dataUsingEncoding:NSUTF8StringEncoding],
        (id) kSecAttrAccessible : (id) kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly,
    };
    SecItemAdd((__bridge CFDictionaryRef) add, NULL);
    cached = generated;
    return cached;
}

} // namespace

int PostJson(const std::string &url, const std::string &body, std::string *out,
             std::string *err) {
    return Request("POST", url, body, out, err);
}

int Get(const std::string &url, std::string *out, std::string *err) {
    return Request("GET", url, std::string(), out, err);
}

std::string AndroidId() {
    @autoreleasepool {
        NSString *s = KeychainDeviceId();
        return s ? std::string([s UTF8String]) : std::string();
    }
}

std::string BuildField(const char *field) {
    if (!field) return std::string();
    @autoreleasepool {
        if (strcmp(field, "FINGERPRINT") == 0) {
            NSString *build = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleVersion"];
            std::string s = "iOS-" + SystemVersionString() + "-" + (build ? [build UTF8String] : "");
            return s;
        }
        if (strcmp(field, "MODEL") == 0 || strcmp(field, "DEVICE") == 0) return HardwareMachine();
        if (strcmp(field, "BRAND") == 0) return std::string("Apple");
        if (strcmp(field, "MANUFACTURER") == 0) return std::string("Apple");
        return std::string();
    }
}

} // namespace petithttp
