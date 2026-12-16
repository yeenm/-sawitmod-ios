// ============================================================================
//  PanelUI.mm — iOS 版面板平台层（卡密输入框 + 平台初始化）
// ============================================================================
#include "PanelUI.h"

#include "PetitAuth.h"
#include "PetitCommon.h"
#include "PetitHttp.h"

#import <UIKit/UIKit.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

namespace panelui {
namespace {

std::atomic<bool> g_installed{false};

UIViewController *TopViewController() {
    UIWindow *key = nil;
    for (UIScene *scene in [UIApplication sharedApplication].connectedScenes) {
        if (![scene isKindOfClass:[UIWindowScene class]]) continue;
        UIWindowScene *ws = (UIWindowScene *) scene;
        for (UIWindow *w in ws.windows) {
            if (w.isKeyWindow) {
                key = w;
                break;
            }
        }
        if (key) break;
    }
    if (!key) key = [UIApplication sharedApplication].windows.firstObject;
    UIViewController *vc = key.rootViewController;
    while (vc.presentedViewController) vc = vc.presentedViewController;
    return vc;
}

void SetCardAndMaybeLogin(NSString *card, BOOL doLogin) {
    if (!card) return;
    const char *utf = [card UTF8String];
    if (!utf) return;
    petit::Log("[PanelUI] 对话框输入卡密: %s (doLogin=%d)", utf, doLogin ? 1 : 0);
    char prev[128] = {0};
    snprintf(prev, sizeof(prev), "%s", petitauth::Card() ? petitauth::Card() : "");
    const bool changed = (prev[0] == 0) || (strcmp(prev, utf) != 0);
    petitauth::SetCard(utf);
    if (doLogin || changed) {
        petitauth::RequestLogin();
        petit::Log("[PanelUI] 卡密%s，自动触发登录", changed ? "已更换" : "按请求");
    }
}

} // namespace

void Install() {
    bool expected = false;
    if (!g_installed.compare_exchange_strong(expected, true)) return;
    petit::Log("[PanelUI] iOS 面板平台层已安装（UI=UIKit/ImGui，HTTP=NSURLSession trust-all）");
}

void ShowCardDialog() {
    NSString *current = [NSString stringWithUTF8String:petitauth::Card() ?: ""] ?: @"";
    dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            UIViewController *top = TopViewController();
            if (!top) {
                petit::Log("[PanelUI] ShowCardDialog: 找不到可用的 UIViewController");
                return;
            }
            UIAlertController *alert =
                    [UIAlertController alertControllerWithTitle:@"星布谷地 · 卡密登录"
                                                        message:nil
                                                 preferredStyle:UIAlertControllerStyleAlert];
            [alert addTextFieldWithConfigurationHandler:^(UITextField *tf) {
                tf.placeholder = @"请输入卡密";
                tf.text = current;
                tf.autocapitalizationType = UITextAutocapitalizationTypeAllCharacters;
                tf.autocorrectionType = UITextAutocorrectionTypeNo;
                tf.secureTextEntry = NO;
            }];
            [alert addAction:[UIAlertAction actionWithTitle:@"登录"
                                                      style:UIAlertActionStyleDefault
                                                    handler:^(UIAlertAction *a) {
                (void) a;
                UITextField *tf = alert.textFields.firstObject;
                NSString *txt = tf.text ?: @"";
                txt = [txt stringByTrimmingCharactersInSet:
                        [NSCharacterSet whitespaceAndNewlineCharacterSet]];
                SetCardAndMaybeLogin(txt, YES);
            }]];
            [alert addAction:[UIAlertAction actionWithTitle:@"只保存"
                                                      style:UIAlertActionStyleDefault
                                                    handler:^(UIAlertAction *a) {
                (void) a;
                UITextField *tf = alert.textFields.firstObject;
                NSString *txt = tf.text ?: @"";
                txt = [txt stringByTrimmingCharactersInSet:
                        [NSCharacterSet whitespaceAndNewlineCharacterSet]];
                SetCardAndMaybeLogin(txt, NO);
            }]];
            [alert addAction:[UIAlertAction actionWithTitle:@"取消"
                                                      style:UIAlertActionStyleCancel
                                                    handler:nil]];
            [top presentViewController:alert animated:YES completion:nil];
        }
    });
}

bool HttpPostJava(const char *url, const char *body, int *outCode, std::string *outResp) {
    if (!url || !body) return false;
    std::string err;
    const int code = petithttp::PostJson(url, body, outResp, &err);
    if (outCode) *outCode = code;
    return true;
}

} // namespace panelui
