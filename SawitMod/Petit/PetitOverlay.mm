// ============================================================================
//  PetitOverlay.mm — iOS 悬浮菜单窗口 + GLES3 ImGui 渲染 + 触摸转发
// ----------------------------------------------------------------------------
//  与安卓 VulkanUI/PanelUI 的对应关系：
//    Android VulkanUI(ImGui 画到游戏交换链) -> 自建 UIWindow + EAGLContext
//    Android Java TouchPad 全屏触控层       -> UIWindow hitTest + touchesBegan...
//    Android Java TimePanel 悬浮按钮        -> ImGui 8 页签面板自带的「菜单」FAB
//  界面与状态完全是 Android 的 PetitPanel.cpp（8 页签，卡密/时间/采集/钓鱼/
//  赶海/捕虫/人物/杂项），这里只负责画布、触摸与字体初始化。
// ============================================================================

#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#import <QuartzCore/QuartzCore.h>
#import <OpenGLES/EAGL.h>
#import <OpenGLES/ES3/gl.h>
#import <OpenGLES/ES3/glext.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <vector>

#include "PetitOverlay.h"
#include "PetitPanel.h"
#include "PetitCommon.h"
#include "Resources/NotoSansSC.h"

#define IMGUI_DEFINE_MATH_OPERATORS
#include "imgui/imgui.h"
#include "imgui/backends/imgui_impl_opengl3.h"

static EAGLContext *g_ctx = nil;
static GLuint g_fbo = 0;
static GLuint g_rbo = 0;
static GLint g_width = 0;
static GLint g_height = 0;
static BOOL g_imguiReady = NO;
static BOOL g_started = NO;

static UIWindow *g_window = nil;
static UIView *g_glView = nil;
static CADisplayLink *g_link = nil;
static UIWindow *g_gameWindow = nil;
static id g_lifecycleObservers[2] = {nil, nil};
static id g_orientationObserver = nil;
static BOOL g_orientationStarted = NO;
static CGFloat g_lastAngle = 0.0;
static std::atomic<bool> g_inForeground{true};

namespace {
enum TouchKind { TouchDown = 0, TouchUp = 1, TouchMove = 2 };
struct TouchEvent {
    int kind;
    float x;
    float y;
};
std::mutex g_touchMutex;
std::vector<TouchEvent> g_touchQueue;
long long g_lastTouchMs = 0;

void PushTouch(int kind, float x, float y) {
    std::lock_guard<std::mutex> lock(g_touchMutex);
    g_touchQueue.push_back({kind, x, y});
}

long long NowMs() {
    return (long long) std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now().time_since_epoch())
            .count();
}

void FlushTouches() {
    std::vector<TouchEvent> events;
    {
        std::lock_guard<std::mutex> lock(g_touchMutex);
        events.swap(g_touchQueue);
    }
    ImGuiIO &io = ImGui::GetIO();
    if (events.size() > 32) events.erase(events.begin(), events.end() - 32);
    for (const TouchEvent &e : events) {
        io.AddMousePosEvent(e.x, e.y);
        if (e.kind == TouchDown) io.AddMouseButtonEvent(0, true);
        else if (e.kind == TouchUp) io.AddMouseButtonEvent(0, false);
    }
    if (!events.empty()) g_lastTouchMs = NowMs();
    // 安卓 VulkanUI 同款兜底：切后台/来电丢 UP 时强制松开鼠标，防止拖拽卡死
    if (io.MouseDown[0] && g_lastTouchMs > 0 && NowMs() - g_lastTouchMs > 1200) {
        io.AddMouseButtonEvent(0, false);
        petit::Log("[Overlay] 触摸超时：强制释放鼠标按下");
    }
}
} // namespace

static UIWindowScene *SMFindWindowScene(void) {
    for (UIScene *scene in [UIApplication sharedApplication].connectedScenes) {
        if (![scene isKindOfClass:[UIWindowScene class]]) continue;
        UIWindowScene *ws = (UIWindowScene *) scene;
        if (ws.activationState == UISceneActivationStateForegroundActive) return ws;
    }
    for (UIScene *scene in [UIApplication sharedApplication].connectedScenes) {
        if ([scene isKindOfClass:[UIWindowScene class]]) return (UIWindowScene *) scene;
    }
    return nil;
}

// 窗口坐标 -> renderbuffer 像素 -> 面板命中判定
static bool SMPointInsideMenuInWindow(CGPoint point) {
    if (!g_imguiReady || !g_glView || g_width <= 0) return false;
    const CGPoint local = [g_glView convertPoint:point fromView:nil];
    const CGFloat scale = (g_glView.bounds.size.width > 1.0)
                                  ? (CGFloat) g_width / g_glView.bounds.size.width
                                  : (CGFloat) [UIScreen mainScreen].scale;
    return petitpanel::WantsTouch((float) (local.x * scale), (float) (local.y * scale));
}

static void SMCreateFramebuffer(UIView *view) {
    if (!g_ctx || !view || !view.layer) return;
    [EAGLContext setCurrentContext:g_ctx];
    if (g_fbo) { glDeleteFramebuffers(1, &g_fbo); g_fbo = 0; }
    if (g_rbo) { glDeleteRenderbuffers(1, &g_rbo); g_rbo = 0; }

    glGenFramebuffers(1, &g_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    glGenRenderbuffers(1, &g_rbo);
    glBindRenderbuffer(GL_RENDERBUFFER, g_rbo);
    [g_ctx renderbufferStorage:GL_RENDERBUFFER fromDrawable:(CAEAGLLayer *) view.layer];
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, g_rbo);
    glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &g_width);
    glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &g_height);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        petit::Log("[Overlay] framebuffer incomplete: 0x%x", glCheckFramebufferStatus(GL_FRAMEBUFFER));
    }
    petit::Log("[Overlay] GL drawable %dx%d", g_width, g_height);
}

static void SMRenderFrame(void) {
    if (!g_ctx || !g_glView || g_width <= 0 || g_height <= 0) return;
    if (!g_inForeground.load()) return;
    if (![EAGLContext setCurrentContext:g_ctx]) return;

    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    glViewport(0, 0, g_width, g_height);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    if (!g_imguiReady) {
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO &io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_IsTouchScreen;
        if (!ImGui_ImplOpenGL3_Init("#version 300 es")) {
            petit::Log("[Overlay] ImGui_ImplOpenGL3_Init failed");
            return;
        }
        // 字体/字号与安卓 VulkanUI 对齐：NotoSansSC 26px，范围覆盖 ASCII/中文标点/CJK
        ImFontConfig fc;
        fc.OversampleH = 1;
        fc.OversampleV = 1;
        // 字体数组在只读数据段（静态常量），不能交给 atlas 释放
        fc.FontDataOwnedByAtlas = false;
        static const ImWchar ranges[] = {0x0020, 0x007E, 0x00B7, 0x00B7,
                                         0x3000, 0x303F, 0x4E00, 0x9FFF, 0};
        if (!io.Fonts->AddFontFromMemoryTTF((void *) NotoSansSC_Regular,
                                            (int) sizeof(NotoSansSC_Regular), 26.0f, &fc,
                                            ranges)) {
            petit::Log("[Overlay] 中文字体加载失败，回退默认字体");
            io.Fonts->AddFontDefault();
        }
        g_imguiReady = YES;
    }

    ImGui_ImplOpenGL3_NewFrame();
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float) g_width, (float) g_height);
    io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
    io.DeltaTime = (g_link && g_link.duration > 0.0) ? (float) g_link.duration : (1.0f / 60.0f);

    FlushTouches();

    ImGui::NewFrame();
    petitpanel::Draw();
    ImGui::Render();
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    [g_ctx presentRenderbuffer:GL_RENDERBUFFER];
}

@interface PetitGLView : UIView
@end

@implementation PetitGLView
+ (Class)layerClass { return [CAEAGLLayer class]; }
- (instancetype)initWithFrame:(CGRect)frame {
    self = [super initWithFrame:frame];
    if (self) {
        self.opaque = NO;
        self.backgroundColor = [UIColor clearColor];
        self.multipleTouchEnabled = YES;
        self.userInteractionEnabled = YES;
        CAEAGLLayer *layer = (CAEAGLLayer *) self.layer;
        layer.opaque = NO;
        layer.drawableProperties = @{
            kEAGLDrawablePropertyRetainedBacking : @NO,
            kEAGLDrawablePropertyColorFormat : kEAGLColorFormatRGBA8,
        };
        layer.contentsScale = [UIScreen mainScreen].scale;
    }
    return self;
}
- (void)layoutSubviews {
    [super layoutSubviews];
    SMCreateFramebuffer(self);
}
- (BOOL)pointInside:(CGPoint)point withEvent:(UIEvent *)event {
    (void) event;
    if (!g_imguiReady) return NO;
    const CGFloat scale = (self.bounds.size.width > 1.0)
                                  ? (CGFloat) g_width / self.bounds.size.width
                                  : [UIScreen mainScreen].scale;
    return petitpanel::WantsTouch((float) (point.x * scale), (float) (point.y * scale));
}
- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    (void) event;
    for (UITouch *touch in touches) {
        const CGPoint p = [touch locationInView:self];
        const CGFloat scale = (self.bounds.size.width > 1.0)
                                      ? (CGFloat) g_width / self.bounds.size.width
                                      : [UIScreen mainScreen].scale;
        PushTouch(TouchDown, (float) (p.x * scale), (float) (p.y * scale));
    }
}
- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    (void) event;
    for (UITouch *touch in touches) {
        const CGPoint p = [touch locationInView:self];
        const CGFloat scale = (self.bounds.size.width > 1.0)
                                      ? (CGFloat) g_width / self.bounds.size.width
                                      : [UIScreen mainScreen].scale;
        PushTouch(TouchMove, (float) (p.x * scale), (float) (p.y * scale));
    }
}
- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    (void) event;
    for (UITouch *touch in touches) {
        const CGPoint p = [touch locationInView:self];
        const CGFloat scale = (self.bounds.size.width > 1.0)
                                      ? (CGFloat) g_width / self.bounds.size.width
                                      : [UIScreen mainScreen].scale;
        PushTouch(TouchUp, (float) (p.x * scale), (float) (p.y * scale));
    }
}
- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    [self touchesEnded:touches withEvent:event];
}
@end

@interface PetitOverlayVC : UIViewController
@end

@implementation PetitOverlayVC
- (BOOL)shouldAutorotate { return NO; }
- (UIInterfaceOrientationMask)supportedInterfaceOrientations {
    return UIInterfaceOrientationMaskLandscape;
}
- (void)loadView {
    PetitGLView *view = [[PetitGLView alloc] initWithFrame:[UIScreen mainScreen].bounds];
    view.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    self.view = view;
    g_glView = view;
}
- (BOOL)prefersStatusBarHidden { return YES; }
- (UIStatusBarStyle)preferredStatusBarStyle { return UIStatusBarStyleLightContent; }
- (BOOL)prefersHomeIndicatorAutoHidden { return YES; }
@end

@interface PetitOverlayWindow : UIWindow
@end

@implementation PetitOverlayWindow
- (BOOL)canBecomeKeyWindow { return NO; }
- (BOOL)canBecomeFocused { return NO; }
- (BOOL)pointInside:(CGPoint)point withEvent:(UIEvent *)event {
    (void) event;
    return SMPointInsideMenuInWindow(point) ? YES : NO;
}
- (UIView *)hitTest:(CGPoint)point withEvent:(UIEvent *)event {
    if (!SMPointInsideMenuInWindow(point)) return nil;
    UIView *hit = [super hitTest:point withEvent:event];
    if (!hit || hit == self) return nil;
    return hit;
}
@end

@interface PetitDisplayLinkTarget : NSObject
- (void)tick:(CADisplayLink *)link;
@end

@implementation PetitDisplayLinkTarget
- (void)tick:(CADisplayLink *)link {
    (void) link;
    @autoreleasepool { SMRenderFrame(); }
}
@end

static PetitDisplayLinkTarget *g_linkTarget = nil;

// ---- 方向：与现有 iOS 悬浮层同一套逻辑（游戏横屏、窗口方向镜像） ----
static UIInterfaceOrientationMask SMInfoPlistOrientationMask(void) {
    NSArray *list = [[NSBundle mainBundle]
            objectForInfoDictionaryKey:@"UISupportedInterfaceOrientations"];
    UIInterfaceOrientationMask mask = 0;
    for (NSString *s in list) {
        if ([s isEqualToString:@"UIInterfaceOrientationPortrait"])
            mask |= UIInterfaceOrientationMaskPortrait;
        else if ([s isEqualToString:@"UIInterfaceOrientationLandscapeLeft"])
            mask |= UIInterfaceOrientationMaskLandscapeLeft;
        else if ([s isEqualToString:@"UIInterfaceOrientationLandscapeRight"])
            mask |= UIInterfaceOrientationMaskLandscapeRight;
        else if ([s isEqualToString:@"UIInterfaceOrientationPortraitUpsideDown"])
            mask |= UIInterfaceOrientationMaskPortraitUpsideDown;
    }
    return mask;
}

static UIInterfaceOrientationMask SMForcedOrientations(void) {
    const UIInterfaceOrientationMask plistMask = SMInfoPlistOrientationMask();
    if (plistMask & (UIInterfaceOrientationMaskLandscapeLeft |
                     UIInterfaceOrientationMaskLandscapeRight)) {
        return (UIInterfaceOrientationMask) (plistMask & UIInterfaceOrientationMaskLandscape);
    }
    return UIInterfaceOrientationMaskLandscape;
}

static UIInterfaceOrientationMask SMOrientationHook(id self, SEL _cmd, UIWindow *window) {
    (void) self;
    (void) _cmd;
    (void) window;
    return SMForcedOrientations();
}

static BOOL g_orientationHookInstalled = NO;
static void SMInstallOrientationOverride(void) {
    if (g_orientationHookInstalled) return;
    id<UIApplicationDelegate> delegate = [UIApplication sharedApplication].delegate;
    if (!delegate) return;
    Class cls = object_getClass(delegate);
    SEL sel = @selector(application:supportedInterfaceOrientationsForWindow:);
    Method m = class_getInstanceMethod(cls, sel);
    if (m) {
        method_setImplementation(m, (IMP) SMOrientationHook);
    } else {
        class_addMethod(cls, sel, (IMP) SMOrientationHook, "Q@:@");
    }
    g_orientationHookInstalled = YES;
    petit::Log("[Overlay] orientation override installed (forced=%lu)",
               (unsigned long) SMForcedOrientations());
}

static CGFloat SMRotationOfView(UIView *view, int depth) {
    if (!view || depth > 3) return 0.0;
    const CGFloat a = atan2(view.transform.b, view.transform.a);
    if (fabs(a) > 0.01) return a;
    for (UIView *sub in view.subviews) {
        const CGFloat b = SMRotationOfView(sub, depth + 1);
        if (fabs(b) > 0.01) return b;
    }
    return 0.0;
}

static CGFloat SMRotationFromGameView(void) {
    for (UIWindow *w in [UIApplication sharedApplication].windows) {
        if (w == g_window) continue;
        const CGFloat a = SMRotationOfView(w.rootViewController.view, 0);
        if (fabs(a) > 0.01) return a;
    }
    return 0.0;
}

static void SMUpdateOrientation(void) {
    if (!g_window || !g_glView) return;
    const CGSize screen = g_window.bounds.size;
    if (screen.width > screen.height) {
        g_lastAngle = 0.0;
        g_glView.transform = CGAffineTransformIdentity;
        g_glView.bounds = CGRectMake(0, 0, screen.width, screen.height);
        g_glView.center = CGPointMake(screen.width * 0.5, screen.height * 0.5);
        [g_glView setNeedsLayout];
        return;
    }
    CGFloat angle = SMRotationFromGameView();
    if (fabs(angle) < 0.01) {
        const UIDeviceOrientation dev = [UIDevice currentDevice].orientation;
        if (dev == UIDeviceOrientationLandscapeLeft) angle = (CGFloat) -M_PI_2;
        else if (dev == UIDeviceOrientationLandscapeRight) angle = (CGFloat) M_PI_2;
        else if (@available(iOS 13.0, *)) {
            const UIInterfaceOrientation io = g_window.windowScene.interfaceOrientation;
            if (io == UIInterfaceOrientationLandscapeLeft) angle = (CGFloat) -M_PI_2;
            else if (io == UIInterfaceOrientationLandscapeRight) angle = (CGFloat) M_PI_2;
        }
    }
    g_lastAngle = angle;
    if (fabs(angle) > 0.01) {
        g_glView.transform = CGAffineTransformMakeRotation(angle);
        g_glView.bounds = CGRectMake(0, 0, screen.height, screen.width);
    } else {
        g_glView.transform = CGAffineTransformIdentity;
        g_glView.bounds = CGRectMake(0, 0, screen.width, screen.height);
    }
    g_glView.center = CGPointMake(screen.width * 0.5, screen.height * 0.5);
    [g_glView setNeedsLayout];
}

namespace petitoverlay {
namespace {

bool StartInternal() {
    if (g_started) return true;
    if (![NSThread isMainThread]) return false;
    UIWindowScene *scene = SMFindWindowScene();
    if (!scene) return false;

    g_ctx = [[EAGLContext alloc] initWithAPI:kEAGLRenderingAPIOpenGLES3];
    if (!g_ctx) {
        petit::Log("[Overlay] EAGLContext(ES3) 创建失败");
        return false;
    }
    [EAGLContext setCurrentContext:g_ctx];

    UIWindow *previousKeyWindow = nil;
    for (UIWindow *w in [UIApplication sharedApplication].windows) {
        if (w.isKeyWindow) { previousKeyWindow = w; break; }
    }
    g_gameWindow = previousKeyWindow;

    PetitOverlayWindow *window = [[PetitOverlayWindow alloc] initWithWindowScene:scene];
    window.frame = scene.coordinateSpace.bounds;
    window.windowLevel = UIWindowLevelAlert + 100.0;
    window.backgroundColor = [UIColor clearColor];
    window.rootViewController = [[PetitOverlayVC alloc] init];
    window.hidden = NO;
    g_window = window;

    if ([[UIDevice currentDevice] userInterfaceIdiom] != UIUserInterfaceIdiomPad) {
        SMInstallOrientationOverride();
    }
    if (previousKeyWindow && previousKeyWindow != window) [previousKeyWindow makeKeyWindow];
    [window.rootViewController.view layoutIfNeeded];

    [[UIDevice currentDevice] beginGeneratingDeviceOrientationNotifications];
    g_orientationStarted = YES;
    SMUpdateOrientation();
    g_orientationObserver = [[NSNotificationCenter defaultCenter]
            addObserverForName:UIDeviceOrientationDidChangeNotification
                        object:nil
                         queue:[NSOperationQueue mainQueue]
                    usingBlock:^(NSNotification *note) {
        (void) note;
        SMUpdateOrientation();
    }];

    if (g_glView) SMCreateFramebuffer(g_glView);
    g_linkTarget = [[PetitDisplayLinkTarget alloc] init];
    g_link = [CADisplayLink displayLinkWithTarget:g_linkTarget selector:@selector(tick:)];
    if (@available(iOS 15.0, *)) {
        g_link.preferredFrameRateRange = CAFrameRateRangeMake(30.0, 60.0, 60.0);
    } else {
        g_link.preferredFramesPerSecond = 60;
    }
    [g_link addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];

    NSNotificationCenter *center = [NSNotificationCenter defaultCenter];
    id bg = [center addObserverForName:UIApplicationDidEnterBackgroundNotification
                                object:nil
                                 queue:[NSOperationQueue mainQueue]
                            usingBlock:^(NSNotification *note) {
        (void) note;
        g_inForeground.store(false);
        g_link.paused = YES;
    }];
    id fg = [center addObserverForName:UIApplicationWillEnterForegroundNotification
                                object:nil
                                 queue:[NSOperationQueue mainQueue]
                            usingBlock:^(NSNotification *note) {
        (void) note;
        g_inForeground.store(true);
        g_link.paused = NO;
    }];
    g_lifecycleObservers[0] = bg;
    g_lifecycleObservers[1] = fg;

    g_started = YES;
    petit::Log("[Overlay] start ok (%dx%d @ %.0fx)", g_width, g_height,
               [UIScreen mainScreen].scale);
    return true;
}

} // namespace

void Install() {
    static std::atomic<bool> scheduled{false};
    if (scheduled.exchange(true)) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        __block int attempt = 0;
        __block void (^tryStart)(void);
        tryStart = ^{
            if (StartInternal()) return;
            if (++attempt >= 60) {
                petit::Log("[Overlay] 启动失败：windowScene 一直不可用");
                return;
            }
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (0.5 * NSEC_PER_SEC)),
                           dispatch_get_main_queue(), tryStart);
        };
        tryStart();
    });
}

bool IsRunning() { return g_started; }
float WidthPx() { return (float) g_width; }
float HeightPx() { return (float) g_height; }

} // namespace petitoverlay
