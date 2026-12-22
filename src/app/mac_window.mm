// Cocoa helpers for the app window on macOS (see mac_window.h). Built with ARC.
#include "mac_window.h"

#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>
#import <objc/runtime.h>

namespace {
NSString *ns(const std::string &s) { return [NSString stringWithUTF8String:s.c_str()] ?: @""; }

NSMenuItem *item(NSString *title, SEL action, NSString *key, NSEventModifierFlags mods = NSEventModifierFlagCommand) {
  NSMenuItem *i = [[NSMenuItem alloc] initWithTitle:title action:action keyEquivalent:key];
  i.keyEquivalentModifierMask = mods;
  return i;
}
}  // namespace

void mac_window_setup(void *nswindow, const char *product) {
  NSString *name = ns(product);
  NSMenu *bar = [[NSMenu alloc] init];

  NSMenuItem *appItem = [[NSMenuItem alloc] init];
  NSMenu *app = [[NSMenu alloc] initWithTitle:name];
  [app addItem:item([@"关于 " stringByAppendingString:name], @selector(orderFrontStandardAboutPanel:), @"", 0)];
  [app addItem:[NSMenuItem separatorItem]];
  [app addItem:item([@"隐藏 " stringByAppendingString:name], @selector(hide:), @"h")];
  [app addItem:item(@"隐藏其他", @selector(hideOtherApplications:), @"h",
                    NSEventModifierFlagCommand | NSEventModifierFlagOption)];
  [app addItem:item(@"显示全部", @selector(unhideAllApplications:), @"", 0)];
  [app addItem:[NSMenuItem separatorItem]];
  // Quit closes the window: the app then shuts down in order (radios, servers) instead of exiting at once
  [app addItem:item([@"退出 " stringByAppendingString:name], @selector(performClose:), @"q")];
  appItem.submenu = app;
  [bar addItem:appItem];

  NSMenuItem *editItem = [[NSMenuItem alloc] init];
  NSMenu *edit = [[NSMenu alloc] initWithTitle:@"编辑"];
  [edit addItem:item(@"撤销", NSSelectorFromString(@"undo:"), @"z")];
  [edit addItem:item(@"重做", NSSelectorFromString(@"redo:"), @"z", NSEventModifierFlagCommand | NSEventModifierFlagShift)];
  [edit addItem:[NSMenuItem separatorItem]];
  [edit addItem:item(@"剪切", @selector(cut:), @"x")];
  [edit addItem:item(@"拷贝", @selector(copy:), @"c")];
  [edit addItem:item(@"粘贴", @selector(paste:), @"v")];
  [edit addItem:item(@"全选", @selector(selectAll:), @"a")];
  editItem.submenu = edit;
  [bar addItem:editItem];

  NSMenuItem *viewItem = [[NSMenuItem alloc] init];
  NSMenu *view = [[NSMenu alloc] initWithTitle:@"显示"];
  [view addItem:item(@"进入全屏", @selector(toggleFullScreen:), @"f",
                     NSEventModifierFlagCommand | NSEventModifierFlagControl)];
  viewItem.submenu = view;
  [bar addItem:viewItem];

  NSMenuItem *winItem = [[NSMenuItem alloc] init];
  NSMenu *win = [[NSMenu alloc] initWithTitle:@"窗口"];
  [win addItem:item(@"最小化", @selector(performMiniaturize:), @"m")];
  [win addItem:item(@"缩放", @selector(performZoom:), @"", 0)];
  winItem.submenu = win;
  [bar addItem:winItem];
  NSApp.windowsMenu = win;

  NSApp.mainMenu = bar;
  if (NSWindow *w = (__bridge NSWindow *)nswindow) {
    w.minSize = NSMakeSize(900, 600);
    w.collectionBehavior |= NSWindowCollectionBehaviorFullScreenPrimary;
    [w center];
  }
  [NSApp activateIgnoringOtherApps:YES];
}

bool mac_toggle_fullscreen(void *nswindow) {
  NSWindow *w = (__bridge NSWindow *)nswindow;
  if (!w) return false;
  const bool was = (w.styleMask & NSWindowStyleMaskFullScreen) != 0;
  [w toggleFullScreen:nil];
  return !was;
}

void mac_alert(const std::string &title, const std::string &text) {
  @autoreleasepool {
    [NSApplication sharedApplication];
    NSAlert *a = [[NSAlert alloc] init];
    a.alertStyle = NSAlertStyleCritical;
    a.messageText = ns(title);
    a.informativeText = ns(text);
    [a runModal];
  }
}

namespace {
// The page's text as a macOS dialog: the first paragraph bold, the rest below it (confirm texts use "\n\n").
NSAlert *page_alert(NSString *msg) {
  NSAlert *a = [[NSAlert alloc] init];
  NSRange r = [msg rangeOfString:@"\n\n"];
  a.messageText = r.location == NSNotFound ? msg : [msg substringToIndex:r.location];
  if (r.location != NSNotFound) a.informativeText = [msg substringFromIndex:r.location + 2];
  return a;
}
}  // namespace

void mac_webview_dialogs(void *wkwebview) {
  WKWebView *web = (__bridge WKWebView *)wkwebview;
  id<WKUIDelegate> d = web.UIDelegate;  // webview's own delegate (it handles the file picker): add to its class
  if (!d) return;
  Class cls = [(NSObject *)d class];
  SEL sa = @selector(webView:runJavaScriptAlertPanelWithMessage:initiatedByFrame:completionHandler:);
  if (!class_getInstanceMethod(cls, sa))
    class_addMethod(cls, sa, imp_implementationWithBlock(^(id, WKWebView *, NSString *msg, WKFrameInfo *, void (^done)(void)) {
      NSAlert *a = page_alert(msg);
      [a addButtonWithTitle:@"确定"];
      [a runModal];
      done();
    }), "v@:@@@@");
  SEL sc = @selector(webView:runJavaScriptConfirmPanelWithMessage:initiatedByFrame:completionHandler:);
  if (!class_getInstanceMethod(cls, sc))
    class_addMethod(cls, sc, imp_implementationWithBlock(^(id, WKWebView *, NSString *msg, WKFrameInfo *, void (^done)(BOOL)) {
      NSAlert *a = page_alert(msg);
      [a addButtonWithTitle:@"确定"];
      [a addButtonWithTitle:@"取消"];
      done([a runModal] == NSAlertFirstButtonReturn);
    }), "v@:@@@@");
  SEL sp = @selector(webView:runJavaScriptTextInputPanelWithPrompt:defaultText:initiatedByFrame:completionHandler:);
  if (!class_getInstanceMethod(cls, sp))
    class_addMethod(cls, sp, imp_implementationWithBlock(^(id, WKWebView *, NSString *msg, NSString *def, WKFrameInfo *,
                                                           void (^done)(NSString *)) {
      NSAlert *a = page_alert(msg);
      [a addButtonWithTitle:@"确定"];
      [a addButtonWithTitle:@"取消"];
      NSTextField *f = [[NSTextField alloc] initWithFrame:NSMakeRect(0, 0, 280, 24)];
      f.stringValue = def ?: @"";
      a.accessoryView = f;
      a.window.initialFirstResponder = f;
      done([a runModal] == NSAlertFirstButtonReturn ? f.stringValue : nil);
    }), "v@:@@@@@");
  // WebKit notes which of these the delegate answers when it is set: set it again so it sees the new ones
  web.UIDelegate = nil;
  web.UIDelegate = d;
}
