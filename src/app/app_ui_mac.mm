// Ventanas de la app en macOS: configuración de audio y MIDI (DSP Server y DSP Local) y el
// mixer en una ventana propia con WebKit (DSP Local).
#include "app/app_ui.hpp"

#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>

#include <string>
#include <vector>

using dspaes::app::AppConfig;
using dspaes::app::Edition;
using dspaes::app::UiHooks;
using dspaes::util::Json;

namespace {
UiHooks g_hooks;
}

static NSString* ns(const std::string& s) { return [NSString stringWithUTF8String:s.c_str()] ?: @""; }
static std::string str(NSString* s) { return s ? std::string([s UTF8String]) : std::string(); }

// ---------- Ventana de configuración ----------

@interface DspSettings : NSObject <NSWindowDelegate>
@property(strong) NSWindow* window;
@property(strong) NSPopUpButton* mode;
@property(strong) NSPopUpButton* device;
@property(strong) NSPopUpButton* rate;
@property(strong) NSPopUpButton* buffer;
@property(strong) NSPopUpButton* iface;
@property(strong) NSTextField* rx;
@property(strong) NSTextField* txName;
@property(strong) NSPopUpButton* midi;
@property(strong) NSTextField* port;
@property(strong) NSTextField* status;
@property(strong) NSTextField* url;
@property(strong) NSMutableArray<NSView*>* caViews;
@property(strong) NSMutableArray<NSView*>* aeViews;
@end

@implementation DspSettings

- (NSTextField*)label:(NSString*)text frame:(NSRect)r bold:(BOOL)bold {
  NSTextField* l = [NSTextField labelWithString:text];
  l.frame = r;
  if (bold) l.font = [NSFont boldSystemFontOfSize:12];
  [self.window.contentView addSubview:l];
  return l;
}

- (NSPopUpButton*)popupAt:(NSRect)r {
  NSPopUpButton* p = [[NSPopUpButton alloc] initWithFrame:r pullsDown:NO];
  [self.window.contentView addSubview:p];
  return p;
}

- (NSTextField*)fieldAt:(NSRect)r placeholder:(NSString*)ph {
  NSTextField* f = [[NSTextField alloc] initWithFrame:r];
  f.placeholderString = ph;
  [self.window.contentView addSubview:f];
  return f;
}

static void add_item(NSPopUpButton* p, NSString* title, NSString* value) {
  [p addItemWithTitle:title];
  // Títulos repetidos: addItemWithTitle no agrega; se usa el último item agregado igual.
  p.lastItem.representedObject = value;
}

static void select_value(NSPopUpButton* p, NSString* value) {
  for (NSMenuItem* it in p.itemArray) {
    if ([it.representedObject isEqual:value]) {
      [p selectItem:it];
      return;
    }
  }
  [p selectItemAtIndex:0];
}

static NSString* value_of(NSPopUpButton* p) {
  id v = p.selectedItem.representedObject;
  return [v isKindOfClass:[NSString class]] ? v : @"";
}

- (void)build {
  const CGFloat W = 500, H = 470;
  self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, W, H)
                                            styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                      NSWindowStyleMaskMiniaturizable
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
  self.window.title = g_hooks.edition == Edition::Server ? @"DSP Server" : @"Audio y MIDI";
  self.window.releasedWhenClosed = NO;
  self.window.delegate = self;
  self.caViews = [NSMutableArray array];
  self.aeViews = [NSMutableArray array];

  CGFloat y = H - 40;
  const CGFloat lx = 20, lw = 110, cx = 135, cw = W - cx - 20, row = 32;
  [self label:@"Audio" frame:NSMakeRect(lx, y, lw, 22) bold:YES];
  self.mode = [self popupAt:NSMakeRect(cx, y - 2, cw, 26)];
  add_item(self.mode, @"Placa de audio (USB, Core Audio)", @"coreaudio");
  add_item(self.mode, @"Red AES67 (Dante)", @"aes67");
  add_item(self.mode, @"Demo (sin audio)", @"demo");
  self.mode.target = self;
  self.mode.action = @selector(modeChanged:);
  y -= row + 6;

  // Placa
  const CGFloat yca = y;
  [self.caViews addObject:[self label:@"Placa" frame:NSMakeRect(lx, y, lw, 22) bold:NO]];
  self.device = [self popupAt:NSMakeRect(cx, y - 2, cw, 26)];
  [self.caViews addObject:self.device];
  y -= row;
  [self.caViews addObject:[self label:@"Frecuencia" frame:NSMakeRect(lx, y, lw, 22) bold:NO]];
  self.rate = [self popupAt:NSMakeRect(cx, y - 2, 150, 26)];
  for (NSString* r in @[ @"44100", @"48000", @"88200", @"96000" ])
    add_item(self.rate, [NSString stringWithFormat:@"%.1f kHz", r.doubleValue / 1000.0], r);
  [self.caViews addObject:self.rate];
  y -= row;
  [self.caViews addObject:[self label:@"Buffer" frame:NSMakeRect(lx, y, lw, 22) bold:NO]];
  self.buffer = [self popupAt:NSMakeRect(cx, y - 2, 150, 26)];
  for (NSString* b in @[ @"16", @"32", @"64", @"128", @"256", @"512", @"1024" ])
    add_item(self.buffer, [b stringByAppendingString:@" muestras"], b);
  [self.caViews addObject:self.buffer];

  // AES67 (en el mismo lugar que la placa; se muestra uno u otro)
  y = yca;
  [self.aeViews addObject:[self label:@"Interfaz" frame:NSMakeRect(lx, y, lw, 22) bold:NO]];
  self.iface = [self popupAt:NSMakeRect(cx, y - 2, cw, 26)];
  [self.aeViews addObject:self.iface];
  y -= row;
  [self.aeViews addObject:[self label:@"Recibir" frame:NSMakeRect(lx, y, lw, 22) bold:NO]];
  self.rx = [self fieldAt:NSMakeRect(cx, y, cw, 22) placeholder:@"CL5 1-8, CL5 9-16"];
  [self.aeViews addObject:self.rx];
  y -= row;
  [self.aeViews addObject:[self label:@"Nombre" frame:NSMakeRect(lx, y, lw, 22) bold:NO]];
  self.txName = [self fieldAt:NSMakeRect(cx, y, 200, 22) placeholder:@"MacDSP"];
  [self.aeViews addObject:self.txName];

  y = yca - 3 * row - 10;
  [self label:@"MIDI" frame:NSMakeRect(lx, y, lw, 22) bold:YES];
  self.midi = [self popupAt:NSMakeRect(cx, y - 2, cw, 26)];
  y -= row;
  [self label:@"Puerto web" frame:NSMakeRect(lx, y, lw, 22) bold:YES];
  self.port = [self fieldAt:NSMakeRect(cx, y, 80, 22) placeholder:@"8080"];
  y -= row + 4;

  NSButton* apply = [NSButton buttonWithTitle:@"Aplicar y reiniciar el audio" target:self action:@selector(apply:)];
  apply.frame = NSMakeRect(W - 20 - 230, y, 230, 30);
  apply.keyEquivalent = @"\r";
  [self.window.contentView addSubview:apply];
  NSButton* reload = [NSButton buttonWithTitle:@"Buscar placas" target:self action:@selector(reload:)];
  reload.frame = NSMakeRect(cx - 6, y, 130, 30);
  [self.window.contentView addSubview:reload];
  y -= 50;

  NSBox* line = [[NSBox alloc] initWithFrame:NSMakeRect(20, y + 30, W - 40, 1)];
  line.boxType = NSBoxSeparator;
  [self.window.contentView addSubview:line];

  [self label:@"Estado" frame:NSMakeRect(lx, y, lw, 22) bold:YES];
  self.status = [NSTextField wrappingLabelWithString:@""];
  self.status.frame = NSMakeRect(cx, y - 28, cw, 48);
  [self.window.contentView addSubview:self.status];
  y -= 64;
  [self label:@"Control web" frame:NSMakeRect(lx, y, lw, 22) bold:YES];
  self.url = [NSTextField labelWithString:ns(g_hooks.url)];
  self.url.selectable = YES;
  self.url.frame = NSMakeRect(cx, y, cw - 120, 22);
  [self.window.contentView addSubview:self.url];
  NSButton* open = [NSButton buttonWithTitle:@"Abrir" target:self action:@selector(openWeb:)];
  open.frame = NSMakeRect(W - 20 - 110, y - 4, 110, 30);
  [self.window.contentView addSubview:open];

  [self fill];
  [self.window center];
  [self.window setFrameAutosaveName:@"DspSettings"];
}

- (void)fill {
  const AppConfig c = g_hooks.config();
  const Json d = g_hooks.devices();
  [self.device removeAllItems];
  add_item(self.device, @"Salida por defecto de la Mac", @"");
  bool found = c.device.empty();
  for (const auto& a : d.get("audio").items()) {
    NSString* t = [NSString stringWithFormat:@"%@ (%d in / %d out)", ns(a.get("name").as_string()),
                                             a.get("inputs").as_int(), a.get("outputs").as_int()];
    add_item(self.device, t, ns(a.get("uid").as_string()));
    found |= a.get("uid").as_string() == c.device;
  }
  if (!found)
    add_item(self.device, [ns(c.device_name.empty() ? c.device : c.device_name) stringByAppendingString:@" (no conectada)"],
             ns(c.device));
  [self.iface removeAllItems];
  bool iface_found = c.iface.empty();
  for (const auto& i : d.get("ifaces").items()) {
    add_item(self.iface,
             [NSString stringWithFormat:@"%@ (%@)", ns(i.get("name").as_string()), ns(i.get("ip").as_string())],
             ns(i.get("name").as_string()));
    iface_found |= i.get("name").as_string() == c.iface;
  }
  if (!iface_found) add_item(self.iface, ns(c.iface), ns(c.iface));
  [self.midi removeAllItems];
  add_item(self.midi, @"Sin MIDI", @"");
  add_item(self.midi, @"Todas las entradas", @"*");
  bool midi_found = c.midi_input.empty() || c.midi_input == "*";
  for (const auto& m : d.get("midi").items()) {
    add_item(self.midi, ns(m.as_string()), ns(m.as_string()));
    midi_found |= m.as_string() == c.midi_input;
  }
  if (!midi_found) add_item(self.midi, [ns(c.midi_input) stringByAppendingString:@" (no conectada)"], ns(c.midi_input));

  select_value(self.mode, ns(c.audio));
  select_value(self.device, ns(c.device));
  select_value(self.rate, [NSString stringWithFormat:@"%d", int(c.sample_rate)]);
  select_value(self.buffer, [NSString stringWithFormat:@"%d", c.buffer]);
  select_value(self.iface, ns(c.iface));
  select_value(self.midi, ns(c.midi_input));
  std::string rx;
  for (const auto& r : c.rx) rx += (rx.empty() ? "" : ", ") + r;
  self.rx.stringValue = ns(rx);
  self.txName.stringValue = ns(c.tx_name);
  self.port.stringValue = [NSString stringWithFormat:@"%d", c.http_port];
  [self modeChanged:nil];
  [self refresh];
}

- (void)modeChanged:(id)sender {
  NSString* m = value_of(self.mode);
  for (NSView* v in self.caViews) v.hidden = ![m isEqual:@"coreaudio"];
  for (NSView* v in self.aeViews) v.hidden = ![m isEqual:@"aes67"];
}

- (void)refresh {
  if (g_hooks.status) self.status.stringValue = ns(g_hooks.status());
}

- (void)reload:(id)sender {
  [self fill];
}

- (void)apply:(id)sender {
  AppConfig c = g_hooks.config();
  c.audio = str(value_of(self.mode));
  c.device = str(value_of(self.device));
  c.sample_rate = value_of(self.rate).doubleValue;
  c.buffer = value_of(self.buffer).intValue;
  c.iface = str(value_of(self.iface));
  c.rx.clear();
  for (NSString* part in [self.rx.stringValue componentsSeparatedByString:@","]) {
    NSString* t = [part stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
    if (t.length) c.rx.push_back(str(t));
  }
  c.tx_name = str(self.txName.stringValue);
  if (c.tx_name.empty()) c.tx_name = "MacDSP";
  c.midi_input = str(value_of(self.midi));
  c.http_port = self.port.intValue > 0 ? self.port.intValue : 8080;
  self.status.stringValue = @"Reiniciando el audio…";
  g_hooks.apply(c);
}

- (void)openWeb:(id)sender {
  [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:ns(g_hooks.url)]];
}

// DSP Server: cerrar la ventana no apaga el servidor (se vuelve a abrir desde el Dock).
- (BOOL)windowShouldClose:(NSWindow*)w {
  [w orderOut:nil];
  return NO;
}

@end

// ---------- Ventana del mixer (DSP Local) ----------

@interface DspLocal : NSObject <NSWindowDelegate, WKNavigationDelegate, WKUIDelegate, WKScriptMessageHandler>
@property(strong) NSWindow* window;
@property(strong) WKWebView* web;
@end

@implementation DspLocal
- (void)build {
  self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 1400, 900)
                                            styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                      NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
  self.window.title = @"DSP Local";
  self.window.releasedWhenClosed = NO;
  self.window.delegate = self;
  self.window.minSize = NSMakeSize(640, 420);
  WKWebViewConfiguration* conf = [[WKWebViewConfiguration alloc] init];
  // "Descargar" un show: la página manda el archivo y acá se elige dónde guardarlo.
  [conf.userContentController addScriptMessageHandler:self name:@"dspSave"];
  self.web = [[WKWebView alloc] initWithFrame:self.window.contentView.bounds configuration:conf];
  self.web.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
  self.web.navigationDelegate = self;
  self.web.UIDelegate = self;  // prompt(), confirm() y elegir archivos, como en un navegador
  [self.window.contentView addSubview:self.web];
  [self.window center];
  [self.window setFrameAutosaveName:@"DspLocal"];
  [self load];
  [self.window makeKeyAndOrderFront:nil];
}
- (void)load {
  // La ventana usa el mismo servidor local que el navegador.
  std::string port = g_hooks.url.substr(g_hooks.url.find_last_of(':') + 1);
  NSURL* u = [NSURL URLWithString:ns("http://127.0.0.1:" + port + "/")];
  [self.web loadRequest:[NSURLRequest requestWithURL:u]];
}
- (void)webView:(WKWebView*)w didFailProvisionalNavigation:(WKNavigation*)n withError:(NSError*)e {
  // El servidor todavía no arrancó (o se está reiniciando): reintentar.
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
    [self load];
  });
}
// ---- Lo que un navegador hace solo y WKWebView deja en manos de la app ----
- (void)webView:(WKWebView*)w runJavaScriptAlertPanelWithMessage:(NSString*)msg
    initiatedByFrame:(WKFrameInfo*)f completionHandler:(void (^)(void))done {
  NSAlert* a = [[NSAlert alloc] init];
  a.messageText = msg;
  [a runModal];
  done();
}
- (void)webView:(WKWebView*)w runJavaScriptConfirmPanelWithMessage:(NSString*)msg
    initiatedByFrame:(WKFrameInfo*)f completionHandler:(void (^)(BOOL))done {
  NSAlert* a = [[NSAlert alloc] init];
  a.messageText = msg;
  [a addButtonWithTitle:@"Aceptar"];
  [a addButtonWithTitle:@"Cancelar"];
  done([a runModal] == NSAlertFirstButtonReturn);
}
- (void)webView:(WKWebView*)w runJavaScriptTextInputPanelWithPrompt:(NSString*)msg
    defaultText:(NSString*)def initiatedByFrame:(WKFrameInfo*)f completionHandler:(void (^)(NSString*))done {
  NSAlert* a = [[NSAlert alloc] init];
  a.messageText = msg;
  [a addButtonWithTitle:@"Aceptar"];
  [a addButtonWithTitle:@"Cancelar"];
  NSTextField* tf = [[NSTextField alloc] initWithFrame:NSMakeRect(0, 0, 280, 24)];
  tf.stringValue = def ? def : @"";
  a.accessoryView = tf;
  [a.window setInitialFirstResponder:tf];
  done([a runModal] == NSAlertFirstButtonReturn ? tf.stringValue : nil);
}
- (void)webView:(WKWebView*)w runOpenPanelWithParameters:(WKOpenPanelParameters*)params
    initiatedByFrame:(WKFrameInfo*)f completionHandler:(void (^)(NSArray<NSURL*>*))done {
  NSOpenPanel* p = [NSOpenPanel openPanel];
  p.canChooseFiles = YES;
  p.canChooseDirectories = NO;
  p.allowsMultipleSelection = params.allowsMultipleSelection;
  [p beginSheetModalForWindow:self.window completionHandler:^(NSModalResponse r) {
    done(r == NSModalResponseOK ? p.URLs : nil);
  }];
}
- (void)userContentController:(WKUserContentController*)uc didReceiveScriptMessage:(WKScriptMessage*)m {
  if (![m.name isEqualToString:@"dspSave"] || ![m.body isKindOfClass:[NSDictionary class]]) return;
  NSDictionary* d = (NSDictionary*)m.body;
  NSString* name = [d[@"name"] isKindOfClass:[NSString class]] ? d[@"name"] : @"Show.dspshow";
  NSString* data = [d[@"data"] isKindOfClass:[NSString class]] ? d[@"data"] : @"";
  NSSavePanel* p = [NSSavePanel savePanel];
  p.nameFieldStringValue = name;
  [p beginSheetModalForWindow:self.window completionHandler:^(NSModalResponse r) {
    if (r != NSModalResponseOK || !p.URL) return;
    NSError* err = nil;
    if (![data writeToURL:p.URL atomically:YES encoding:NSUTF8StringEncoding error:&err]) {
      NSAlert* a = [[NSAlert alloc] init];
      a.messageText = @"No se pudo guardar el archivo";
      a.informativeText = err.localizedDescription ?: @"";
      [a runModal];
    }
  }];
}
// DSP Local: cerrar la ventana del mixer cierra la app.
- (BOOL)windowShouldClose:(NSWindow*)w {
  if (g_hooks.quit) g_hooks.quit();
  return YES;
}
@end

// ---------- Menú y Dock ----------

@interface DspAppDelegate : NSObject <NSApplicationDelegate>
@end

namespace {
DspSettings* g_settings = nil;
DspLocal* g_local = nil;
DspAppDelegate* g_delegate = nil;

void show_settings() {
  if (!g_settings) {
    g_settings = [[DspSettings alloc] init];
    [g_settings build];
  } else {
    [g_settings fill];
  }
  [g_settings.window makeKeyAndOrderFront:nil];
  [NSApp activateIgnoringOtherApps:YES];
}
}  // namespace

@implementation DspAppDelegate
- (BOOL)applicationShouldHandleReopen:(NSApplication*)app hasVisibleWindows:(BOOL)visible {
  if (g_hooks.edition == Edition::Local && g_local) [g_local.window makeKeyAndOrderFront:nil];
  else show_settings();
  return YES;
}
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)app {
  // Se cierra ordenado desde el bucle principal (guarda el estado y apaga el audio).
  if (g_hooks.quit) g_hooks.quit();
  return NSTerminateCancel;
}
- (void)showSettings:(id)sender {
  show_settings();
}
- (void)openWeb:(id)sender {
  [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:ns(g_hooks.url)]];
}
@end

static void build_menu() {
  NSMenu* bar = [[NSMenu alloc] init];
  NSString* app_name = g_hooks.edition == Edition::Local ? @"DSP Local" : @"DSP Server";

  NSMenuItem* app_item = [[NSMenuItem alloc] init];
  NSMenu* app_menu = [[NSMenu alloc] initWithTitle:app_name];
  NSMenuItem* settings = [app_menu addItemWithTitle:@"Audio y MIDI…" action:@selector(showSettings:) keyEquivalent:@","];
  settings.target = g_delegate;
  NSMenuItem* web = [app_menu addItemWithTitle:@"Abrir el control web en el navegador"
                                        action:@selector(openWeb:)
                                 keyEquivalent:@"b"];
  web.target = g_delegate;
  [app_menu addItem:[NSMenuItem separatorItem]];
  [app_menu addItemWithTitle:@"Ocultar" action:@selector(hide:) keyEquivalent:@"h"];
  [app_menu addItem:[NSMenuItem separatorItem]];
  [app_menu addItemWithTitle:[@"Salir de " stringByAppendingString:app_name]
                      action:@selector(terminate:)
               keyEquivalent:@"q"];
  app_item.submenu = app_menu;
  [bar addItem:app_item];

  // Editar: para copiar y pegar en los campos y en la ventana del mixer.
  NSMenuItem* edit_item = [[NSMenuItem alloc] init];
  NSMenu* edit = [[NSMenu alloc] initWithTitle:@"Edición"];
  [edit addItemWithTitle:@"Deshacer" action:@selector(undo:) keyEquivalent:@"z"];
  [edit addItemWithTitle:@"Rehacer" action:@selector(redo:) keyEquivalent:@"Z"];
  [edit addItem:[NSMenuItem separatorItem]];
  [edit addItemWithTitle:@"Cortar" action:@selector(cut:) keyEquivalent:@"x"];
  [edit addItemWithTitle:@"Copiar" action:@selector(copy:) keyEquivalent:@"c"];
  [edit addItemWithTitle:@"Pegar" action:@selector(paste:) keyEquivalent:@"v"];
  [edit addItemWithTitle:@"Seleccionar todo" action:@selector(selectAll:) keyEquivalent:@"a"];
  edit_item.submenu = edit;
  [bar addItem:edit_item];

  NSMenuItem* win_item = [[NSMenuItem alloc] init];
  NSMenu* win = [[NSMenu alloc] initWithTitle:@"Ventana"];
  [win addItemWithTitle:@"Minimizar" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
  win_item.submenu = win;
  [bar addItem:win_item];
  NSApp.windowsMenu = win;

  NSApp.mainMenu = bar;
}

namespace dspaes::app {

bool app_ui_supported() { return true; }

void start_app_ui(const UiHooks& hooks) {
  g_hooks = hooks;
  g_delegate = [[DspAppDelegate alloc] init];
  NSApp.delegate = g_delegate;
  build_menu();
  if (hooks.edition == Edition::Local) {
    g_local = [[DspLocal alloc] init];
    [g_local build];
  } else {
    show_settings();
  }
}

void refresh_app_ui() {
  if (g_settings && g_settings.window.visible) [g_settings refresh];
}

void stop_app_ui() {
  [g_settings.window orderOut:nil];
  [g_local.window orderOut:nil];
  g_settings = nil;
  g_local = nil;
}

}  // namespace dspaes::app
