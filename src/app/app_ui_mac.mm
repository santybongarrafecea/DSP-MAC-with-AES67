// Ventanas de la app en macOS: conexión (IP y puerto, en DSP Server), configuración de audio y MIDI (DSP Server y DSP Local) y el
// mixer en una ventana propia con WebKit (DSP Local).
#include "app/app_ui.hpp"

#import <AppKit/AppKit.h>
#import <SystemConfiguration/SystemConfiguration.h>
#import <WebKit/WebKit.h>

#include <algorithm>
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

static NSString* app_title() { return g_hooks.edition == Edition::Local ? @"DSP Local" : @"DSP Server"; }
static void show_settings();

// Desde esta misma Mac: no depende de que haya red.
static void open_web_here() {
  [[NSWorkspace sharedWorkspace]
      openURL:[NSURL URLWithString:[NSString stringWithFormat:@"http://localhost:%d", g_hooks.port]]];
}

// "Wi-Fi", "Ethernet", "USB 10/100/1000 LAN"... como en Configuración del Sistema.
static NSString* iface_title(const std::string& name) {
  NSString* bsd = ns(name);
  NSString* title = bsd;
  NSArray* all = CFBridgingRelease(SCNetworkInterfaceCopyAll());
  for (id item in all) {
    SCNetworkInterfaceRef i = (__bridge SCNetworkInterfaceRef)item;
    NSString* b = (__bridge NSString*)SCNetworkInterfaceGetBSDName(i);
    NSString* d = (__bridge NSString*)SCNetworkInterfaceGetLocalizedDisplayName(i);
    if (d.length && [b isEqualToString:bsd]) title = [NSString stringWithFormat:@"%@ (%@)", d, bsd];
  }
  return title;
}

// ---------- Ventana de conexión (DSP Server) ----------

@interface DspConnection : NSObject <NSWindowDelegate>
@property(strong) NSWindow* window;
@property(strong) NSTextField* status;
@property(copy) NSArray<NSString*>* shown;  // direcciones que se ven ahora
@end

@implementation DspConnection

- (void)build {
  self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 460, 220)
                                            styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                      NSWindowStyleMaskMiniaturizable
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
  self.window.title = app_title();
  self.window.releasedWhenClosed = NO;
  self.window.delegate = self;
  [self refresh];
  [self.window center];
}

- (void)label:(NSString*)text x:(CGFloat)x y:(CGFloat)y w:(CGFloat)w h:(CGFloat)h font:(NSFont*)font
        color:(NSColor*)color {
  NSTextField* l = [NSTextField wrappingLabelWithString:text];
  l.frame = NSMakeRect(x, y, w, h);
  l.font = font;
  l.textColor = color;
  [self.window.contentView addSubview:l];
}

- (NSButton*)button:(NSString*)title x:(CGFloat)x y:(CGFloat)y w:(CGFloat)w action:(SEL)action {
  NSButton* b = [NSButton buttonWithTitle:title target:self action:action];
  b.frame = NSMakeRect(x, y, w, 30);
  [self.window.contentView addSubview:b];
  return b;
}

- (void)layout:(const std::vector<dspaes::app::NetIface>&)addrs {
  const CGFloat W = 460, row = 62;
  const size_t rows = std::max<size_t>(addrs.size(), 1);
  const CGFloat H = 56 + row * CGFloat(rows) + 122;
  // Crece o se achica hacia abajo: la barra de título queda donde estaba.
  NSRect f = [self.window frameRectForContentRect:NSMakeRect(0, 0, W, H)];
  f.origin.x = self.window.frame.origin.x;
  f.origin.y = NSMaxY(self.window.frame) - f.size.height;
  [self.window setFrame:f display:NO];
  self.window.contentView.subviews = @[];

  NSFont* small = [NSFont systemFontOfSize:12];
  CGFloat y = H - 46;
  [self label:@"Conectate desde el navegador de otro equipo en la misma red:" x:20 y:y w:W - 40 h:20
         font:[NSFont systemFontOfSize:13] color:NSColor.labelColor];
  y -= 10;
  if (addrs.empty()) {
    [self label:@"Esta Mac no está conectada a ninguna red. Conectá el cable o el Wi-Fi y la dirección aparece acá."
              x:20 y:y - 44 w:W - 40 h:40 font:[NSFont systemFontOfSize:13] color:NSColor.secondaryLabelColor];
  }
  for (size_t i = 0; i < addrs.size(); ++i) {
    const CGFloat ry = y - row * CGFloat(i + 1);
    NSTextField* a = [NSTextField labelWithString:[NSString stringWithFormat:@"%@:%d", ns(addrs[i].ip), g_hooks.port]];
    a.font = [NSFont monospacedDigitSystemFontOfSize:27 weight:NSFontWeightSemibold];
    a.selectable = YES;
    a.frame = NSMakeRect(18, ry + 20, W - 18 - 110, 34);
    [self.window.contentView addSubview:a];
    [self label:iface_title(addrs[i].name) x:20 y:ry + 2 w:W - 130 h:17 font:small color:NSColor.secondaryLabelColor];
    [self button:@"Copiar" x:W - 20 - 80 y:ry + 20 w:80 action:@selector(copyAddress:)].tag = NSInteger(i);
  }
  y -= row * CGFloat(rows) + 8;

  NSBox* line = [[NSBox alloc] initWithFrame:NSMakeRect(20, y, W - 40, 1)];
  line.boxType = NSBoxSeparator;
  [self.window.contentView addSubview:line];
  self.status = [NSTextField wrappingLabelWithString:@""];
  self.status.font = small;
  self.status.frame = NSMakeRect(20, y - 46, W - 40, 36);
  [self.window.contentView addSubview:self.status];

  [self button:@"Audio y MIDI…" x:14 y:16 w:140 action:@selector(settings:)];
  [self button:@"Abrir en esta Mac" x:W - 14 - 160 y:16 w:160 action:@selector(open:)].keyEquivalent = @"\r";
}

// Una vez por segundo: la IP puede cambiar al enchufar un cable o cambiar de Wi-Fi.
- (void)refresh {
  const auto addrs = g_hooks.addresses();
  NSMutableArray<NSString*>* now = [NSMutableArray array];
  for (const auto& a : addrs) [now addObject:ns(a.name + " " + a.ip)];
  if (!self.shown || ![self.shown isEqualToArray:now]) {
    self.shown = now;
    [self layout:addrs];
  }
  self.status.stringValue = ns(g_hooks.status());
}

- (void)copyAddress:(NSButton*)sender {
  if (sender.tag >= NSInteger(self.shown.count)) return;
  NSString* ip = [self.shown[NSUInteger(sender.tag)] componentsSeparatedByString:@" "].lastObject;
  [NSPasteboard.generalPasteboard clearContents];
  [NSPasteboard.generalPasteboard setString:[NSString stringWithFormat:@"http://%@:%d", ip, g_hooks.port]
                                    forType:NSPasteboardTypeString];
  sender.title = @"Copiado";
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
    sender.title = @"Copiar";
  });
}

- (void)settings:(id)sender {
  show_settings();
}

- (void)open:(id)sender {
  open_web_here();
}

// Cerrar la ventana no apaga el servidor: se vuelve a abrir desde el Dock.
- (BOOL)windowShouldClose:(NSWindow*)w {
  [w orderOut:nil];
  return NO;
}

@end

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
  const CGFloat W = 500, H = 420;
  self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, W, H)
                                            styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                      NSWindowStyleMaskMiniaturizable
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
  self.window.title = @"Audio y MIDI";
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

// Cerrar la ventana no apaga el servidor (se vuelve a abrir desde el menú).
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
  NSURL* u = [NSURL URLWithString:ns("http://127.0.0.1:" + std::to_string(g_hooks.port) + "/")];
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
NSWindow* g_startup = nil;
NSTextField* g_startup_label = nil;
DspConnection* g_connection = nil;
DspSettings* g_settings = nil;
DspLocal* g_local = nil;
DspAppDelegate* g_delegate = nil;

void show_connection() {
  if (!g_connection) {
    g_connection = [[DspConnection alloc] init];
    [g_connection build];
  }
  [g_connection.window makeKeyAndOrderFront:nil];
}
}  // namespace

static void show_settings() {
  if (!g_settings) {
    g_settings = [[DspSettings alloc] init];
    [g_settings build];
  } else {
    [g_settings fill];
  }
  [g_settings.window makeKeyAndOrderFront:nil];
  [NSApp activateIgnoringOtherApps:YES];
}

@implementation DspAppDelegate
- (BOOL)applicationShouldHandleReopen:(NSApplication*)app hasVisibleWindows:(BOOL)visible {
  if (g_hooks.edition == Edition::Local && g_local) [g_local.window makeKeyAndOrderFront:nil];
  else show_connection();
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
- (void)showConnection:(id)sender {
  show_connection();
}
- (void)openWeb:(id)sender {
  open_web_here();
}
@end

static void build_menu() {
  NSMenu* bar = [[NSMenu alloc] init];
  NSString* app_name = app_title();

  NSMenuItem* app_item = [[NSMenuItem alloc] init];
  NSMenu* app_menu = [[NSMenu alloc] initWithTitle:app_name];
  NSMenuItem* conn = [app_menu addItemWithTitle:@"IP y puerto de conexión" action:@selector(showConnection:) keyEquivalent:@"i"];
  conn.target = g_delegate;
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

void show_startup(const std::string& what) {
  @autoreleasepool {
    if (!g_startup) {
      [NSApplication sharedApplication];
      [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
      [NSApp finishLaunching];
      g_startup = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 460, 90)
                                              styleMask:NSWindowStyleMaskTitled
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
      g_startup.title = @"Iniciando el DSP";
      g_startup.releasedWhenClosed = NO;
      g_startup_label = [NSTextField wrappingLabelWithString:@""];
      g_startup_label.frame = NSMakeRect(20, 20, 420, 50);
      [g_startup.contentView addSubview:g_startup_label];
      [g_startup center];
      [g_startup makeKeyAndOrderFront:nil];
      [NSApp activateIgnoringOtherApps:YES];
    }
    g_startup_label.stringValue = ns(what);
    // Todavía no corre el bucle de la app: se atienden acá los eventos pendientes para que se dibuje.
    while (NSEvent* e = [NSApp nextEventMatchingMask:NSEventMaskAny
                                           untilDate:[NSDate dateWithTimeIntervalSinceNow:0.02]
                                              inMode:NSDefaultRunLoopMode
                                             dequeue:YES])
      [NSApp sendEvent:e];
    [g_startup displayIfNeeded];
  }
}

static void close_startup() {
  [g_startup orderOut:nil];
  g_startup = nil;
  g_startup_label = nil;
}

bool ask_other_port(int port, const std::string& error) {
  close_startup();
  NSAlert* a = [[NSAlert alloc] init];
  a.messageText = [NSString stringWithFormat:@"No se pudo abrir el puerto %d", port];
  a.informativeText = [NSString
      stringWithFormat:@"Puede que ya haya otro DSP abierto (DSP Server, DSP Local o aes67-dsp en la Terminal). "
                       @"Si es así, salí y cerrá ese primero.\n\nDetalle: %@",
                       ns(error)];
  [a addButtonWithTitle:@"Salir"];
  [a addButtonWithTitle:@"Usar otro puerto"];
  return [a runModal] == NSAlertSecondButtonReturn;
}

void start_app_ui(const UiHooks& hooks) {
  close_startup();
  g_hooks = hooks;
  g_delegate = [[DspAppDelegate alloc] init];
  NSApp.delegate = g_delegate;
  build_menu();
  if (hooks.edition == Edition::Local) {
    g_local = [[DspLocal alloc] init];
    [g_local build];
  } else {
    show_connection();
  }
}

void refresh_app_ui() {
  if (g_connection && g_connection.window.visible) [g_connection refresh];
  if (g_settings && g_settings.window.visible) [g_settings refresh];
}

void stop_app_ui() {
  [g_connection.window orderOut:nil];
  [g_settings.window orderOut:nil];
  [g_local.window orderOut:nil];
  g_connection = nil;
  g_settings = nil;
  g_local = nil;
}

}  // namespace dspaes::app
