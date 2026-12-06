// RinCast Streamer entry point on macOS: menu bar app (NSStatusItem + native approval alerts +
// hotplug display notifications) with a --cli fallback for headless/terminal runs.
#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <CoreGraphics/CoreGraphics.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/file.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "app.h"
#include "platform/posix/platform_main.h"
#include "rc/platform.h"
#include "rc/socket.h"
#include "settings.h"
#include "util.h"

namespace {

std::atomic<uint64_t> g_displayChangeGen{0};

void OnDisplayReconfig(CGDirectDisplayID, CGDisplayChangeSummaryFlags flags, void*) {
    if (flags & kCGDisplayBeginConfigurationFlag) return;
    const uint64_t gen = ++g_displayChangeGen;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 400 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        if (g_displayChangeGen.load() == gen) rcs::App::Get().OnDisplayChanged();
    });
}

NSString* ToNS(const std::string& s) {
    if (s.empty()) return @"";
    NSString* out = [[NSString alloc] initWithBytes:s.data() length:s.size() encoding:NSUTF8StringEncoding];
    return out ? out : @"";
}

// Draws RinCast's mark (ring, core, broadcast arc) as an 18x18 template image for the menu bar.
NSImage* MakeStatusImage(bool connected) {
    NSImage* img = [NSImage imageWithSize:NSMakeSize(18, 18)
                                  flipped:NO
                           drawingHandler:^BOOL(NSRect) {
                               [[NSColor blackColor] set];

                               NSBezierPath* ring = [NSBezierPath bezierPathWithOvalInRect:NSMakeRect(4.5, 4.5, 9.0, 9.0)];
                               ring.lineWidth = 1.7;
                               [ring stroke];

                               [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(7.4, 7.4, 3.2, 3.2)] fill];

                               NSBezierPath* arc = [NSBezierPath bezierPath];
                               [arc appendBezierPathWithArcWithCenter:NSMakePoint(9.0, 9.0)
                                                               radius:7.4
                                                           startAngle:-65.0
                                                             endAngle:77.0];
                               arc.lineWidth = 1.5;
                               arc.lineCapStyle = NSLineCapStyleRound;
                               [arc stroke];

                               if (connected) {
                                   [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(13.2, 1.4, 3.8, 3.8)] fill];
                               }
                               return YES;
                           }];
    [img setTemplate:YES];
    return img;
}

void ActivateApp() {
    if (@available(macOS 14.0, *)) {
        [NSApp activate];
    } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        [NSApp activateIgnoringOtherApps:YES];
#pragma clang diagnostic pop
    }
}

// ---- --cli fallback ---------------------------------------------------------

std::atomic<bool> g_cliQuit{false};
void OnCliSignal(int) { g_cliQuit = true; }

std::mutex g_cliMutex;
std::string g_cliPending;

void OnCliUi(const std::string& text) {
    rcs::json m;
    try {
        m = rcs::json::parse(text);
    } catch (...) {
        return;
    }
    const std::string type = m.value("type", "");
    if (type == "approval") {
        std::lock_guard lock(g_cliMutex);
        g_cliPending = m.value("deviceId", "");
        std::printf("\n%s (%s) at %s wants to connect. Allow? [y = always, o = once, n = no] ",
                    m.value("deviceName", "A headset").c_str(), m.value("model", "").c_str(),
                    m.value("address", "").c_str());
        std::fflush(stdout);
    } else if (type == "approvalEnded") {
        std::lock_guard lock(g_cliMutex);
        g_cliPending.clear();
    }
}

void AnswerCli(char c) {
    std::string device;
    {
        std::lock_guard lock(g_cliMutex);
        device = std::exchange(g_cliPending, {});
    }
    if (device.empty()) return;
    const bool allow = c == 'y' || c == 'o';
    rcs::App::Get().HandleUiMessage(
        rcs::json{{"type", allow ? "approve" : "deny"}, {"deviceId", device}, {"remember", c == 'y'}}.dump());
    std::printf(allow ? "Allowed.\n" : "Denied.\n");
}

int RunCli() {
    signal(SIGINT, OnCliSignal);
    signal(SIGTERM, OnCliSignal);
    signal(SIGPIPE, SIG_IGN);
    if (!rcs::PreparePlatform()) return 1;
    if (!rcs::App::Get().Init()) {
        std::fprintf(stderr, "RinCast Streamer could not start its network service. Is another copy running?\n");
        return 1;
    }
    rcs::App::Get().SetUiSink(OnCliUi);
    std::printf("RinCast Streamer %s is running as \"%s\". Ctrl+C to stop.\n", rcs::App::Get().Version().c_str(),
                rcs::ComputerName().c_str());
    int64_t lastTick = 0;
    bool haveStdin = true;
    while (!g_cliQuit) {
        pollfd p{haveStdin ? STDIN_FILENO : -1, POLLIN, 0};
        if (poll(&p, 1, 200) > 0 && (p.revents & (POLLIN | POLLHUP))) {
            char line[64] = {};
            if (!fgets(line, sizeof(line), stdin)) {
                haveStdin = false;
            } else {
                AnswerCli(char(line[0] | 0x20));
            }
        }
        if (rc::NowNs() - lastTick > 1'000'000'000LL) {
            lastTick = rc::NowNs();
            rcs::App::Get().Tick();
        }
    }
    rcs::App::Get().SetUiSink(nullptr);
    rcs::App::Get().Shutdown();
    return 0;
}

}  // namespace

@interface RcMacDelegate : NSObject <NSApplicationDelegate, NSMenuDelegate>
@property(nonatomic, strong) NSStatusItem* statusItem;
@property(nonatomic, strong) NSMenu* menu;
@property(nonatomic, strong) NSTimer* tickTimer;
@property(nonatomic, strong) dispatch_source_t sigintSource;
@property(nonatomic, strong) dispatch_source_t sigtermSource;
@property(nonatomic, assign) int lockFd;
@property(nonatomic, assign) BOOL displayHooked;
@property(nonatomic, assign) BOOL connected;
@property(nonatomic, copy) NSString* sessionDevice;
@property(nonatomic, copy) NSString* sessionAddress;
@property(nonatomic, assign) double sessionMbps;
@property(nonatomic, assign) double sessionRttMs;
@property(nonatomic, assign) NSInteger sessionDisplays;
@property(nonatomic, copy) NSString* pendingDeviceId;
@property(nonatomic, copy) NSString* pendingDeviceName;
@property(nonatomic, copy) NSString* pendingModel;
@property(nonatomic, copy) NSString* pendingAddress;
@property(nonatomic, assign) BOOL showingApproval;
@end

@implementation RcMacDelegate

- (void)applicationDidFinishLaunching:(NSNotification*)notification {
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    rcs::PreparePlatform();

    if (!rcs::App::Get().Init()) {
        ActivateApp();
        NSAlert* alert = [[NSAlert alloc] init];
        alert.alertStyle = NSAlertStyleCritical;
        alert.messageText = @"RinCast Streamer Could Not Start";
        alert.informativeText = @"Could not open the streaming network ports. Is another copy already running?";
        [alert addButtonWithTitle:@"Quit"];
        [alert runModal];
        [NSApp terminate:nil];
        return;
    }

    CGDisplayRegisterReconfigurationCallback(&OnDisplayReconfig, nullptr);
    self.displayHooked = YES;

    __weak RcMacDelegate* weakSelf = self;
    rcs::App::Get().SetUiSink([weakSelf](const std::string& text) {
        rcs::json m;
        try {
            m = rcs::json::parse(text);
        } catch (...) {
            return;
        }
        NSString* type = ToNS(m.value("type", ""));
        if ([type isEqualToString:@"approval"]) {
            NSString* devId = ToNS(m.value("deviceId", ""));
            NSString* devName = ToNS(m.value("deviceName", "A headset"));
            NSString* model = ToNS(m.value("model", ""));
            NSString* addr = ToNS(m.value("address", ""));
            dispatch_async(dispatch_get_main_queue(), ^{
                RcMacDelegate* s = weakSelf;
                if (!s) return;
                s.pendingDeviceId = devId;
                s.pendingDeviceName = devName;
                s.pendingModel = model;
                s.pendingAddress = addr;
                [s promptApprovalIfNeeded];
            });
        } else if ([type isEqualToString:@"approvalEnded"]) {
            dispatch_async(dispatch_get_main_queue(), ^{
                RcMacDelegate* s = weakSelf;
                if (!s) return;
                s.pendingDeviceId = nil;
                s.pendingDeviceName = nil;
                s.pendingModel = nil;
                s.pendingAddress = nil;
                if (s.showingApproval) [NSApp abortModal];
            });
        } else if ([type isEqualToString:@"session"]) {
            const bool conn = m.value("connected", false);
            NSString* dev = ToNS(m.value("deviceName", ""));
            dispatch_async(dispatch_get_main_queue(), ^{
                RcMacDelegate* s = weakSelf;
                if (!s) return;
                s.connected = conn;
                s.sessionDevice = conn ? dev : nil;
                if (!conn) {
                    s.sessionAddress = nil;
                    s.sessionMbps = 0;
                    s.sessionRttMs = 0;
                    s.sessionDisplays = 0;
                }
                [s updateStatusIcon];
            });
        } else if ([type isEqualToString:@"stats"]) {
            const auto sess = m.value("session", rcs::json());
            if (!sess.is_object()) return;
            NSString* addr = ToNS(sess.value("address", ""));
            NSString* dev = ToNS(sess.value("deviceName", ""));
            const double rtt = sess.value("rttMs", 0.0);
            double mbps = 0.0;
            NSInteger displays = 0;
            if (sess.contains("desktop") && sess["desktop"].is_array()) {
                displays = NSInteger(sess["desktop"].size());
                for (const auto& d : sess["desktop"]) mbps += d.value("mbps", 0.0);
            }
            dispatch_async(dispatch_get_main_queue(), ^{
                RcMacDelegate* s = weakSelf;
                if (!s) return;
                s.connected = YES;
                if (dev.length) s.sessionDevice = dev;
                s.sessionAddress = addr;
                s.sessionMbps = mbps;
                s.sessionRttMs = rtt;
                s.sessionDisplays = displays;
                [s updateStatusIcon];
            });
        }
    });

    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    self.menu = [[NSMenu alloc] initWithTitle:@"RinCast Streamer"];
    self.menu.delegate = self;
    self.menu.autoenablesItems = NO;
    self.statusItem.menu = self.menu;
    [self updateStatusIcon];

    self.tickTimer = [NSTimer scheduledTimerWithTimeInterval:1.0
                                                     repeats:YES
                                                       block:^(NSTimer*) {
                                                           rcs::App::Get().Tick();
                                                       }];

    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    self.sigintSource = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGINT, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(self.sigintSource, ^{ [NSApp terminate:nil]; });
    dispatch_resume(self.sigintSource);
    self.sigtermSource = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(self.sigtermSource, ^{ [NSApp terminate:nil]; });
    dispatch_resume(self.sigtermSource);
}

- (void)applicationWillTerminate:(NSNotification*)notification {
    [self.tickTimer invalidate];
    self.tickTimer = nil;
    if (self.displayHooked) {
        CGDisplayRemoveReconfigurationCallback(&OnDisplayReconfig, nullptr);
        self.displayHooked = NO;
    }
    rcs::App::Get().SetUiSink(nullptr);
    rcs::App::Get().Shutdown();
    if (self.lockFd >= 0) {
        flock(self.lockFd, LOCK_UN);
        close(self.lockFd);
        self.lockFd = -1;
    }
}

- (void)updateStatusIcon {
    if (!self.statusItem.button) return;
    self.statusItem.button.image = MakeStatusImage(self.connected);
    self.statusItem.button.toolTip = self.connected && self.sessionDevice.length
                                         ? [NSString stringWithFormat:@"RinCast Streamer — Connected to %@", self.sessionDevice]
                                         : @"RinCast Streamer";
}

- (void)promptApprovalIfNeeded {
    if (self.showingApproval || !self.pendingDeviceId.length) return;
    self.showingApproval = YES;
    NSString* deviceId = [self.pendingDeviceId copy];
    NSString* name = self.pendingDeviceName.length ? self.pendingDeviceName : @"A headset";
    NSString* model = self.pendingModel;
    NSString* address = self.pendingAddress;

    ActivateApp();
    NSAlert* alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleInformational;
    alert.messageText = [NSString stringWithFormat:@"Allow %@ to connect?", name];
    if (model.length && ![model isEqualToString:name]) {
        alert.informativeText = [NSString stringWithFormat:@"%@ at %@ wants to view and control this Mac's screen.", model, address];
    } else {
        alert.informativeText = [NSString stringWithFormat:@"%@ wants to view and control this Mac's screen.", address];
    }
    [alert addButtonWithTitle:@"Always Allow"];
    [alert addButtonWithTitle:@"Allow Once"];
    [alert addButtonWithTitle:@"Deny"];
    const NSModalResponse resp = [alert runModal];
    self.showingApproval = NO;

    // If the headset timed out while the dialog was open, don't commit a stale answer.
    if (![self.pendingDeviceId isEqualToString:deviceId]) return;
    self.pendingDeviceId = nil;
    self.pendingDeviceName = nil;
    self.pendingModel = nil;
    self.pendingAddress = nil;

    if (resp == NSAlertFirstButtonReturn || resp == NSAlertSecondButtonReturn) {
        rcs::App::Get().HandleUiMessage(
            rcs::json{{"type", "approve"}, {"deviceId", deviceId.UTF8String}, {"remember", resp == NSAlertFirstButtonReturn}}
                .dump());
    } else if (resp == NSAlertThirdButtonReturn) {
        rcs::App::Get().HandleUiMessage(rcs::json{{"type", "deny"}, {"deviceId", deviceId.UTF8String}}.dump());
    }
}

- (void)menuNeedsUpdate:(NSMenu*)menu {
    [menu removeAllItems];
    const rcs::Settings st = rcs::SettingsStore::Get().Snapshot();

    auto addHeader = ^(NSString* title) {
        NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:title action:nil keyEquivalent:@""];
        item.enabled = NO;
        [menu addItem:item];
    };
    auto addAction = ^(NSString* title, SEL action, BOOL enabled) {
        NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:title action:action keyEquivalent:@""];
        item.target = self;
        item.enabled = enabled;
        [menu addItem:item];
        return item;
    };
    auto addToggle = ^(NSString* title, SEL action, BOOL on) {
        NSMenuItem* item = addAction(title, action, YES);
        item.state = on ? NSControlStateValueOn : NSControlStateValueOff;
        return item;
    };

    addHeader([NSString stringWithFormat:@"RinCast Streamer %@", ToNS(rcs::App::Get().Version())]);
    if (self.connected) {
        NSString* dev = self.sessionDevice.length ? self.sessionDevice : @"Headset";
        NSString* status = self.sessionAddress.length
                               ? [NSString stringWithFormat:@"Connected: %@ (%@)", dev, self.sessionAddress]
                               : [NSString stringWithFormat:@"Connected: %@", dev];
        addHeader(status);
        if (self.sessionDisplays > 0 || self.sessionRttMs > 0) {
            addHeader([NSString stringWithFormat:@"  %ld display%@ · %.1f Mbps · %.1f ms",
                                                 long(self.sessionDisplays), self.sessionDisplays == 1 ? @"" : @"s",
                                                 self.sessionMbps, self.sessionRttMs]);
        }
    } else {
        addHeader(@"Waiting for headset");
    }

    if (self.pendingDeviceId.length) {
        [menu addItem:[NSMenuItem separatorItem]];
        NSString* name = self.pendingDeviceName.length ? self.pendingDeviceName : @"Headset";
        addAction([NSString stringWithFormat:@"Review Connection Request (%@)…", name], @selector(onReviewApproval:), YES);
    }

    if (self.connected) {
        addAction(@"Disconnect Headset", @selector(onDisconnect:), YES);
    }

    [menu addItem:[NSMenuItem separatorItem]];
    addToggle(@"Allow Mouse & Keyboard Input", @selector(onToggleDesktopInput:), st.desktopInput);
    addToggle(@"Stream Mac Audio", @selector(onToggleStreamAudio:), st.streamAudio);
    addToggle(@"Prevent Display Sleep", @selector(onTogglePreventSleep:), st.preventSleep);
    addToggle(@"Start at Login", @selector(onToggleStartAtLogin:), st.startWithWindows);

    [menu addItem:[NSMenuItem separatorItem]];
    const bool screenOk = CGPreflightScreenCaptureAccess();
    const bool axOk = AXIsProcessTrusted();
    addAction(screenOk ? @"✓ Screen Recording Allowed" : @"⚠ Allow Screen Recording…", @selector(onOpenScreenPrivacy:), YES);
    addAction(axOk ? @"✓ Accessibility Allowed" : @"⚠ Allow Accessibility…", @selector(onOpenAxPrivacy:), YES);

    const std::vector<std::string> ips = rcs::App::Get().Cloud().LanAddresses();
    const std::string ip = ips.empty() ? "No LAN IP" : ips.front();
    NSMenuItem* addrItem = addAction([NSString stringWithFormat:@"This Mac: %@ (%@)", ToNS(st.pcName), ToNS(ip)],
                                     @selector(onCopyAddress:), !ips.empty());
    addrItem.representedObject = ToNS(ip);

    NSMenuItem* trustedRoot = [[NSMenuItem alloc] initWithTitle:@"Trusted Headsets" action:nil keyEquivalent:@""];
    NSMenu* trustedMenu = [[NSMenu alloc] initWithTitle:@"Trusted Headsets"];
    trustedMenu.autoenablesItems = NO;
    if (st.trustedDevices.empty()) {
        NSMenuItem* empty = [[NSMenuItem alloc] initWithTitle:@"None yet" action:nil keyEquivalent:@""];
        empty.enabled = NO;
        [trustedMenu addItem:empty];
    } else {
        for (const auto& d : st.trustedDevices) {
            const std::string label = rcs::HeadsetName(d.model).empty() ? d.name : rcs::HeadsetName(d.model);
            NSString* title = [NSString stringWithFormat:@"Remove %@", ToNS(label.empty() ? d.id : label)];
            NSMenuItem* di = [[NSMenuItem alloc] initWithTitle:title action:@selector(onRemoveTrusted:) keyEquivalent:@""];
            di.target = self;
            di.representedObject = ToNS(d.id);
            [trustedMenu addItem:di];
        }
    }
    trustedRoot.submenu = trustedMenu;
    [menu addItem:trustedRoot];

    [menu addItem:[NSMenuItem separatorItem]];
    addAction(@"Open Logs Folder", @selector(onOpenLogs:), YES);
    addAction(@"Quit RinCast Streamer", @selector(terminate:), YES).target = NSApp;
}

- (void)toggleSetting:(const char*)key value:(BOOL)current {
    rcs::App::Get().HandleUiMessage(
        rcs::json{{"type", "setSettings"}, {"settings", {{key, !current}}}}.dump());
}

- (void)onReviewApproval:(id)sender { [self promptApprovalIfNeeded]; }
- (void)onDisconnect:(id)sender { rcs::App::Get().HandleUiMessage(rcs::json{{"type", "disconnect"}}.dump()); }
- (void)onToggleDesktopInput:(id)sender {
    [self toggleSetting:"desktopInput" value:rcs::SettingsStore::Get().Snapshot().desktopInput];
}
- (void)onToggleStreamAudio:(id)sender {
    [self toggleSetting:"streamAudio" value:rcs::SettingsStore::Get().Snapshot().streamAudio];
}
- (void)onTogglePreventSleep:(id)sender {
    [self toggleSetting:"preventSleep" value:rcs::SettingsStore::Get().Snapshot().preventSleep];
}
- (void)onToggleStartAtLogin:(id)sender {
    [self toggleSetting:"startWithWindows" value:rcs::SettingsStore::Get().Snapshot().startWithWindows];
}

- (void)onOpenScreenPrivacy:(id)sender {
    [[NSWorkspace sharedWorkspace]
        openURL:[NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture"]];
}

- (void)onOpenAxPrivacy:(id)sender {
    [[NSWorkspace sharedWorkspace]
        openURL:[NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"]];
}

- (void)onCopyAddress:(NSMenuItem*)sender {
    NSString* ip = sender.representedObject;
    if (!ip.length) return;
    NSPasteboard* pb = [NSPasteboard generalPasteboard];
    [pb clearContents];
    [pb setString:ip forType:NSPasteboardTypeString];
}

- (void)onRemoveTrusted:(NSMenuItem*)sender {
    NSString* devId = sender.representedObject;
    if (!devId.length) return;
    rcs::App::Get().HandleUiMessage(rcs::json{{"type", "removeTrusted"}, {"deviceId", devId.UTF8String}}.dump());
}

- (void)onOpenLogs:(id)sender {
    NSString* dir = ToNS((rcs::DataDir() / "logs").string());
    [[NSWorkspace sharedWorkspace] openURL:[NSURL fileURLWithPath:dir isDirectory:YES]];
}

@end

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--cli") == 0) return RunCli();
    }
    @autoreleasepool {
        [NSApplication sharedApplication];
        const std::string lockPath = (rcs::DataDir() / "streamer.lock").string();
        const int lockFd = open(lockPath.c_str(), O_CREAT | O_RDWR, 0600);
        if (lockFd >= 0 && flock(lockFd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK) {
            close(lockFd);
            ActivateApp();
            NSAlert* alert = [[NSAlert alloc] init];
            alert.alertStyle = NSAlertStyleInformational;
            alert.messageText = @"RinCast Streamer Is Already Running";
            alert.informativeText = @"Look for the RinCast icon in the menu bar at the top of your screen.";
            [alert addButtonWithTitle:@"OK"];
            [alert runModal];
            return 0;
        }
        RcMacDelegate* delegate = [[RcMacDelegate alloc] init];
        delegate.lockFd = lockFd;
        [NSApp setDelegate:delegate];
        [NSApp run];
    }
    return 0;
}
