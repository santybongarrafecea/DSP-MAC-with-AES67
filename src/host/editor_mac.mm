// Ventanas de plugins en macOS (AU con su vista Cocoa o la genérica, VST3 con IPlugView),
// bucle principal de la app y transmisión de la ventana al navegador.
#if defined(__APPLE__)

#import <AppKit/AppKit.h>
#import <AudioToolbox/AudioToolbox.h>
#import <AudioUnit/AUCocoaUIView.h>
#import <CoreAudioKit/CoreAudioKit.h>
#import <ImageIO/ImageIO.h>
#import <CoreImage/CoreImage.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "host/editor.hpp"

#if defined(DSP_WITH_VST3)
#include "pluginterfaces/gui/iplugview.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#endif

using namespace dspaes::host;

// ---------- cuadros para el navegador ----------

namespace {
struct FrameSink {
  std::mutex mu;
  EditorFrame latest;
  bool fresh = false;
  int max_width = 1280;
  float quality = 0.6f;
};

// CGImage -> JPEG (achicado a max_width si hace falta).
bool encode_jpeg(CGImageRef img, int max_width, float quality, std::string& out) {
  size_t w = CGImageGetWidth(img), h = CGImageGetHeight(img);
  if (w == 0 || h == 0) return false;
  CGImageRef src = img;
  CGImageRef scaled = nullptr;
  if (max_width > 0 && w > size_t(max_width)) {
    const size_t nw = size_t(max_width), nh = size_t(double(h) * double(nw) / double(w));
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(nullptr, nw, nh, 8, 0, cs,
                                             kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGColorSpaceRelease(cs);
    if (!ctx) return false;
    CGContextSetInterpolationQuality(ctx, kCGInterpolationMedium);
    CGContextDrawImage(ctx, CGRectMake(0, 0, nw, nh), img);
    scaled = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    src = scaled;
  }
  CFMutableDataRef data = CFDataCreateMutable(kCFAllocatorDefault, 0);
  CGImageDestinationRef dst = CGImageDestinationCreateWithData(data, CFSTR("public.jpeg"), 1, nullptr);
  bool ok = false;
  if (dst) {
    NSDictionary* props = @{(__bridge NSString*)kCGImageDestinationLossyCompressionQuality : @(quality)};
    CGImageDestinationAddImage(dst, src, (__bridge CFDictionaryRef)props);
    ok = CGImageDestinationFinalize(dst);
    CFRelease(dst);
  }
  if (ok) out.assign(reinterpret_cast<const char*>(CFDataGetBytePtr(data)), size_t(CFDataGetLength(data)));
  CFRelease(data);
  if (scaled) CGImageRelease(scaled);
  return ok;
}
}  // namespace

API_AVAILABLE(macos(12.3))
@interface DspStreamOutput : NSObject <SCStreamOutput>
@property(nonatomic) std::shared_ptr<FrameSink> sink;
@property(nonatomic) NSSize points;  // tamaño de la ventana en puntos
@end

@implementation DspStreamOutput
- (void)stream:(SCStream*)stream didOutputSampleBuffer:(CMSampleBufferRef)buf ofType:(SCStreamOutputType)type {
  if (type != SCStreamOutputTypeScreen) return;
  CVImageBufferRef pix = CMSampleBufferGetImageBuffer(buf);
  if (!pix) return;  // cuadro sin cambios
  CIImage* ci = [CIImage imageWithCVImageBuffer:pix];
  static CIContext* ctx = [CIContext contextWithOptions:nil];
  CGImageRef img = [ctx createCGImage:ci fromRect:ci.extent];
  if (!img) return;
  auto sink = self.sink;
  std::string jpeg;
  const bool ok = encode_jpeg(img, sink->max_width, sink->quality, jpeg);
  CGImageRelease(img);
  if (!ok) return;
  std::lock_guard<std::mutex> lk(sink->mu);
  sink->latest.jpeg = std::move(jpeg);
  sink->latest.width = int(self.points.width);
  sink->latest.height = int(self.points.height);
  sink->fresh = true;
}
@end

// ---------- ventanas ----------

@class DspEditorDelegate;

namespace {

#if defined(DSP_WITH_VST3)
using namespace Steinberg;

// Marco para la vista VST3: el plugin pide cambiar de tamaño.
class PlugFrame : public IPlugFrame {
 public:
  NSWindow* window = nil;
  tresult PLUGIN_API resizeView(IPlugView* view, ViewRect* r) override {
    if (!view || !r) return kInvalidArgument;
    [window setContentSize:NSMakeSize(r->getWidth(), r->getHeight())];
    view->onSize(r);
    return kResultTrue;
  }
  tresult PLUGIN_API queryInterface(const TUID iid, void** obj) override {
    if (FUnknownPrivate::iidEqual(iid, IPlugFrame::iid) || FUnknownPrivate::iidEqual(iid, FUnknown::iid)) {
      *obj = static_cast<IPlugFrame*>(this);
      return kResultOk;
    }
    *obj = nullptr;
    return kNoInterface;
  }
  uint32 PLUGIN_API addRef() override { return 1; }
  uint32 PLUGIN_API release() override { return 1; }
};
#endif

struct Editor {
  std::shared_ptr<Processor> proc;
  NSWindow* window = nil;
  DspEditorDelegate* delegate = nil;
#if defined(DSP_WITH_VST3)
  IPtr<IPlugView> plugview;
  PlugFrame frame;
#endif
  // Transmisión
  std::shared_ptr<FrameSink> sink;
  id stream = nil;   // SCStream
  id output = nil;   // DspStreamOutput
  NSTimer* timer = nil;  // alternativa sin ScreenCaptureKit
  bool tearing_down = false;
};

std::map<const Processor*, std::unique_ptr<Editor>> g_editors;
std::function<void()> g_closed_cb;
std::atomic<bool> g_gui{false};

void destroy_editor(const Processor* key);
}  // namespace

@interface DspEditorDelegate : NSObject <NSWindowDelegate>
@property(nonatomic) const void* key;
@end

@implementation DspEditorDelegate
- (void)windowWillClose:(NSNotification*)n {
  const Processor* key = static_cast<const Processor*>(self.key);
  dispatch_async(dispatch_get_main_queue(), ^{
    destroy_editor(key);
    if (g_closed_cb) g_closed_cb();
  });
}
@end

namespace {

void stop_stream(Editor& e) {
  if (e.timer) {
    [e.timer invalidate];
    e.timer = nil;
  }
  if (e.stream) {
    if (@available(macOS 12.3, *)) {
      SCStream* s = e.stream;
      [s stopCaptureWithCompletionHandler:^(NSError*) {
      }];
    }
    e.stream = nil;
    e.output = nil;
  }
  e.sink.reset();
}

void destroy_editor(const Processor* key) {
  auto it = g_editors.find(key);
  if (it == g_editors.end() || it->second->tearing_down) return;
  Editor& e = *it->second;
  e.tearing_down = true;
  stop_stream(e);
#if defined(DSP_WITH_VST3)
  if (e.plugview) {
    e.plugview->setFrame(nullptr);
    e.plugview->removed();
    e.plugview = nullptr;
  }
#endif
  if (e.window) {
    e.window.delegate = nil;
    [e.window orderOut:nil];
    e.window.contentView = [[NSView alloc] initWithFrame:NSZeroRect];
    [e.window close];
    e.window = nil;
  }
  g_editors.erase(it);  // libera el procesador si el mixer ya lo había sacado
}

NSView* make_au_view(AudioUnit au, std::string& error) {
  NSView* view = nil;
  UInt32 size = 0;
  Boolean writable = false;
  if (AudioUnitGetPropertyInfo(au, kAudioUnitProperty_CocoaUI, kAudioUnitScope_Global, 0, &size,
                               &writable) == noErr &&
      size >= sizeof(AudioUnitCocoaViewInfo)) {
    std::vector<uint8_t> buf(size);
    auto* info = reinterpret_cast<AudioUnitCocoaViewInfo*>(buf.data());
    if (AudioUnitGetProperty(au, kAudioUnitProperty_CocoaUI, kAudioUnitScope_Global, 0, info, &size) ==
        noErr) {
      const UInt32 n = UInt32((size - sizeof(CFURLRef)) / sizeof(CFStringRef));
      NSURL* url = (__bridge NSURL*)info->mCocoaAUViewBundleLocation;
      NSString* cls = n > 0 ? (__bridge NSString*)info->mCocoaAUViewClass[0] : nil;
      NSBundle* bundle = url ? [NSBundle bundleWithURL:url] : nil;
      Class c = (bundle && cls) ? [bundle classNamed:cls] : nil;
      if (c && [c conformsToProtocol:@protocol(AUCocoaUIBase)]) {
        id<AUCocoaUIBase> factory = [[c alloc] init];
        view = [factory uiViewForAudioUnit:au withSize:NSZeroSize];
      }
      if (info->mCocoaAUViewBundleLocation) CFRelease(info->mCocoaAUViewBundleLocation);
      for (UInt32 i = 0; i < n; ++i) {
        if (info->mCocoaAUViewClass[i]) CFRelease(info->mCocoaAUViewClass[i]);
      }
    }
  }
  if (!view) view = [[AUGenericView alloc] initWithAudioUnit:au];  // sin vista propia
  if (!view) error = "el plugin no tiene interfaz";
  return view;
}

}  // namespace

namespace dspaes::host {

bool editor_supported() { return true; }

void set_editor_closed_callback(std::function<void()> cb) { g_closed_cb = std::move(cb); }

bool is_editor_open(const Processor* p) { return g_editors.count(p) > 0; }

void close_editor(const Processor* p) { destroy_editor(p); }

void close_editors_not_in(const std::vector<const Processor*>& alive) {
  std::vector<const Processor*> gone;
  for (const auto& [k, e] : g_editors) {
    if (std::find(alive.begin(), alive.end(), k) == alive.end()) gone.push_back(k);
  }
  for (auto* k : gone) destroy_editor(k);
}

bool open_editor(const std::shared_ptr<Processor>& p, const std::string& title, std::string& error) {
  if (!g_gui) {
    error = "el programa corre sin ventanas (--no-gui)";
    return false;
  }
  auto it = g_editors.find(p.get());
  if (it != g_editors.end()) {
    [it->second->window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    return true;
  }
  auto e = std::make_unique<Editor>();
  e->proc = p;
  NSView* content = nil;
  NSSize size = NSMakeSize(400, 300);
  if (p->native_kind() == NativeKind::AudioUnit) {
    content = make_au_view(static_cast<AudioUnit>(p->native_handle()), error);
    if (!content) return false;
    size = content.frame.size;
    if (size.width < 50 || size.height < 50) size = NSMakeSize(480, 320);
  }
#if defined(DSP_WITH_VST3)
  else if (p->native_kind() == NativeKind::Vst3Controller) {
    auto* ctrl = static_cast<Vst::IEditController*>(p->native_handle());
    if (!ctrl) {
      error = "el plugin no tiene controlador";
      return false;
    }
    IPtr<IPlugView> view = owned(ctrl->createView(Vst::ViewType::kEditor));
    if (!view || view->isPlatformTypeSupported(kPlatformTypeNSView) != kResultTrue) {
      error = "el plugin no tiene interfaz para macOS";
      return false;
    }
    ViewRect r;
    if (view->getSize(&r) == kResultOk && r.getWidth() > 0 && r.getHeight() > 0) {
      size = NSMakeSize(r.getWidth(), r.getHeight());
    }
    content = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, size.width, size.height)];
    e->plugview = view;
  }
#endif
  else {
    error = "este procesador no tiene ventana propia; usá el panel de parámetros";
    return false;
  }

  NSWindow* w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, size.width, size.height)
                                            styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                      NSWindowStyleMaskMiniaturizable
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
  w.releasedWhenClosed = NO;
  w.title = [NSString stringWithUTF8String:title.c_str()];
  w.contentView = content;
  e->window = w;
  e->delegate = [[DspEditorDelegate alloc] init];
  e->delegate.key = p.get();
  w.delegate = e->delegate;
#if defined(DSP_WITH_VST3)
  if (e->plugview) {
    e->frame.window = w;
    e->plugview->setFrame(&e->frame);
    if (e->plugview->attached((__bridge void*)content, kPlatformTypeNSView) != kResultOk) {
      e->plugview->setFrame(nullptr);
      [w close];
      error = "el plugin no pudo abrir su interfaz";
      return false;
    }
  }
#endif
  [w center];
  [w makeKeyAndOrderFront:nil];
  [NSApp activateIgnoringOtherApps:YES];
  g_editors[p.get()] = std::move(e);
  return true;
}

void run_on_main(const std::function<void()>& fn) {
  if (!g_gui || [NSThread isMainThread]) {
    fn();
    return;
  }
  // Se encola en el hilo principal y se espera. Si el bucle principal termina mientras tanto
  // (al cerrar el programa), lo ejecuta este hilo para no quedar trabado.
  auto claimed = std::make_shared<std::atomic<bool>>(false);
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  const std::function<void()>* f = &fn;
  dispatch_async(dispatch_get_main_queue(), ^{
    if (claimed->exchange(true)) return;
    (*f)();
    dispatch_semaphore_signal(done);
  });
  while (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC)) != 0) {
    if (!g_gui && !claimed->exchange(true)) {
      fn();
      return;
    }
  }
}

void run_main_loop(const std::function<bool()>& each_second, bool gui,
                   const std::function<void()>& on_start, bool regular_app) {
  if (!gui) {
    while (each_second()) [NSThread sleepForTimeInterval:1.0];
    return;
  }
  @autoreleasepool {
    [NSApplication sharedApplication];
    // Sin ícono en el Dock: es un servidor que muestra ventanas de plugins a pedido.
    [NSApp setActivationPolicy:regular_app ? NSApplicationActivationPolicyRegular
                                           : NSApplicationActivationPolicyAccessory];
    g_gui = true;
    if (on_start) on_start();
    if (regular_app) [NSApp activateIgnoringOtherApps:YES];
    [NSTimer scheduledTimerWithTimeInterval:1.0
                                    repeats:YES
                                      block:^(NSTimer* t) {
                                        if (!each_second()) {
                                          [t invalidate];
                                          std::vector<const Processor*> none;
                                          close_editors_not_in(none);
                                          [NSApp stop:nil];
                                          // stop: actúa después del próximo evento.
                                          NSEvent* ev = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                                                           location:NSZeroPoint
                                                                      modifierFlags:0
                                                                          timestamp:0
                                                                       windowNumber:0
                                                                            context:nil
                                                                            subtype:0
                                                                              data1:0
                                                                              data2:0];
                                          [NSApp postEvent:ev atStart:YES];
                                        }
                                      }];
    [NSApp run];
    g_gui = false;
  }
}

// ---------- transmisión (paso 2) ----------

bool start_editor_stream(const Processor* p, int fps, int max_width, float quality, std::string& error) {
  auto it = g_editors.find(p);
  if (it == g_editors.end()) {
    error = "la ventana del plugin no está abierta";
    return false;
  }
  Editor& e = *it->second;
  if (e.sink) return true;  // ya transmite
  e.sink = std::make_shared<FrameSink>();
  e.sink->max_width = max_width;
  e.sink->quality = quality;
  fps = std::max(1, std::min(fps, 30));

  const Processor* key = p;
  auto start_fallback = [key, fps]() {
    // Dibuja la vista en memoria. No necesita permisos, pero algunos plugins que dibujan
    // con OpenGL o Metal pueden salir en negro.
    auto itf = g_editors.find(key);
    if (itf == g_editors.end() || !itf->second->sink || itf->second->timer) return;
    Editor& e = *itf->second;
    std::shared_ptr<FrameSink> sink = e.sink;
    NSWindow* w = e.window;
    e.timer = [NSTimer scheduledTimerWithTimeInterval:1.0 / fps
                                              repeats:YES
                                                block:^(NSTimer*) {
                                                  NSView* v = w.contentView;
                                                  if (!v || !sink) return;
                                                  NSBitmapImageRep* rep = [v bitmapImageRepForCachingDisplayInRect:v.bounds];
                                                  if (!rep) return;
                                                  [v cacheDisplayInRect:v.bounds toBitmapImageRep:rep];
                                                  std::string jpeg;
                                                  if (!encode_jpeg(rep.CGImage, sink->max_width, sink->quality, jpeg)) return;
                                                  std::lock_guard<std::mutex> lk(sink->mu);
                                                  sink->latest.jpeg = std::move(jpeg);
                                                  sink->latest.width = int(v.bounds.size.width);
                                                  sink->latest.height = int(v.bounds.size.height);
                                                  sink->fresh = true;
                                                }];
  };

  // Sin permiso de "Grabación de pantalla", macOS no deja capturar la ventana tal como se ve y
  // la alternativa sale en blanco con los plugins que dibujan con Metal/OpenGL (casi todos los
  // Waves). Se pide el permiso (macOS muestra el aviso la primera vez) y se avisa en la UI.
  if (!CGPreflightScreenCaptureAccess()) {
    CGRequestScreenCaptureAccess();
    error = "Falta el permiso de Grabación de pantalla. Activalo para la app desde la que corre el "
            "programa (Terminal, por ejemplo) en Configuración del Sistema > Privacidad y seguridad > "
            "Grabación de pantalla y audio del sistema, y después reiniciá el programa. Mientras tanto "
            "algunos plugins se van a ver en blanco.";
    std::fprintf(stderr, "Ventana del plugin: %s\n", error.c_str());
    start_fallback();
    return true;
  }
  if (@available(macOS 12.3, *)) {
    // ScreenCaptureKit: captura la ventana tal como se ve (incluye OpenGL/Metal). La primera
    // vez macOS pide permiso de "Grabación de pantalla"; si se niega, se usa la alternativa.
    // La ventana tiene que estar en pantalla y dibujada antes de capturarla: recién abierta,
    // ScreenCaptureKit todavía no la lista. Se la trae al frente y se reintenta unos segundos
    // antes de recurrir a la captura alternativa (que con Waves sale en blanco).
    [e.window orderFrontRegardless];
    [e.window displayIfNeeded];
    const CGWindowID wid = CGWindowID(e.window.windowNumber);
    const NSSize pts = e.window.contentView.bounds.size;
    const CGFloat scale = e.window.backingScaleFactor;
    std::shared_ptr<FrameSink> sink = e.sink;
    auto attempt = std::make_shared<std::function<void(int)>>();
    std::weak_ptr<std::function<void(int)>> weak_attempt = attempt;
    *attempt = [=](int n) {
    auto again = weak_attempt.lock();
    [SCShareableContent getShareableContentExcludingDesktopWindows:NO
                                               onScreenWindowsOnly:NO
                                                 completionHandler:^(SCShareableContent* content, NSError* err) {
      dispatch_async(dispatch_get_main_queue(), ^{
        auto it2 = g_editors.find(key);
        if (it2 == g_editors.end() || it2->second->sink != sink) return;  // se cerró o se reinició
        Editor& ed = *it2->second;
        SCWindow* target = nil;
        for (SCWindow* w in content.windows) {
          if (w.windowID == wid) target = w;
        }
        if ((err || !target) && n < 20 && again) {
          dispatch_after(dispatch_time(DISPATCH_TIME_NOW, int64_t(0.15 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            (*again)(n + 1);
          });
          return;
        }
        if (err || !target) {
          std::fprintf(stderr, "Ventana del plugin: ScreenCaptureKit no la encuentra (%s); uso la captura alternativa\n",
                       err ? err.localizedDescription.UTF8String : "sin ventana");
          start_fallback();
          return;
        }
        SCContentFilter* filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:target];
        SCStreamConfiguration* cfg = [[SCStreamConfiguration alloc] init];
        cfg.width = size_t(pts.width * scale);
        cfg.height = size_t(pts.height * scale);
        // Solo el contenido (sin la barra de título): así las coordenadas del navegador
        // coinciden con las de la vista del plugin.
        {
          const NSRect fr = ed.window.frame;
          const NSRect cr = [ed.window contentRectForFrameRect:fr];
          cfg.sourceRect = CGRectMake(0, fr.size.height - cr.size.height, cr.size.width, cr.size.height);
        }
        cfg.minimumFrameInterval = CMTimeMake(1, fps);
        cfg.showsCursor = NO;
        cfg.queueDepth = 3;
        cfg.pixelFormat = kCVPixelFormatType_32BGRA;
        DspStreamOutput* out = [[DspStreamOutput alloc] init];
        out.sink = sink;
        out.points = pts;
        SCStream* stream = [[SCStream alloc] initWithFilter:filter configuration:cfg delegate:nil];
        NSError* addErr = nil;
        [stream addStreamOutput:out
                           type:SCStreamOutputTypeScreen
             sampleHandlerQueue:dispatch_get_global_queue(QOS_CLASS_UTILITY, 0)
                          error:&addErr];
        if (addErr) {
          start_fallback();
          return;
        }
        ed.stream = stream;
        ed.output = out;
        [stream startCaptureWithCompletionHandler:^(NSError* startErr) {
          if (!startErr) {
            std::fprintf(stderr, "Ventana del plugin: transmitiendo con ScreenCaptureKit\n");
            return;
          }
          std::fprintf(stderr, "Ventana del plugin: ScreenCaptureKit falló (%s); uso la captura alternativa\n",
                       startErr.localizedDescription.UTF8String);
          dispatch_async(dispatch_get_main_queue(), ^{
            auto it3 = g_editors.find(key);
            if (it3 == g_editors.end() || it3->second->sink != sink) return;
            it3->second->stream = nil;
            it3->second->output = nil;
            start_fallback();
          });
        }];
      });
    }];
    };
    // Primer intento con un instante de margen para que la ventana se dibuje.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, int64_t(0.12 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
      (*attempt)(0);
    });
  } else {
    start_fallback();
  }
  return true;
}

void stop_editor_stream(const Processor* p) {
  auto it = g_editors.find(p);
  if (it != g_editors.end()) stop_stream(*it->second);
}

bool take_editor_frame(const Processor* p, EditorFrame& out) {
  auto it = g_editors.find(p);
  if (it == g_editors.end() || !it->second->sink) return false;
  auto& sink = *it->second->sink;
  std::lock_guard<std::mutex> lk(sink.mu);
  if (!sink.fresh) return false;
  out = sink.latest;
  sink.fresh = false;
  return true;
}

bool send_editor_input(const Processor* p, const EditorInput& in) {
  auto it = g_editors.find(p);
  if (it == g_editors.end()) return false;
  NSWindow* w = it->second->window;
  NSView* v = w.contentView;
  const NSSize sz = v.bounds.size;
  // El navegador manda coordenadas desde arriba a la izquierda; AppKit usa abajo a la izquierda.
  const NSPoint loc = NSMakePoint(in.x, sz.height - in.y);
  NSEventModifierFlags mods = 0;
  if (in.shift) mods |= NSEventModifierFlagShift;
  if (in.alt) mods |= NSEventModifierFlagOption;
  if (in.ctrl) mods |= NSEventModifierFlagControl;
  if (in.meta) mods |= NSEventModifierFlagCommand;
  const NSTimeInterval ts = [[NSProcessInfo processInfo] systemUptime];
  const bool right = in.button == 2;
  NSEventType type;
  if (in.type == "down") type = right ? NSEventTypeRightMouseDown : NSEventTypeLeftMouseDown;
  else if (in.type == "up") type = right ? NSEventTypeRightMouseUp : NSEventTypeLeftMouseUp;
  else if (in.type == "drag") type = right ? NSEventTypeRightMouseDragged : NSEventTypeLeftMouseDragged;
  else if (in.type == "move") type = NSEventTypeMouseMoved;
  else if (in.type == "wheel") {
    CGEventRef ce = CGEventCreateScrollWheelEvent(nullptr, kCGScrollEventUnitPixel, 2,
                                                  int32_t(-in.dy), int32_t(-in.dx));
    if (!ce) return false;
    const NSPoint screen = [w convertPointToScreen:loc];
    const CGFloat primary_h = NSScreen.screens.firstObject.frame.size.height;
    CGEventSetLocation(ce, CGPointMake(screen.x, primary_h - screen.y));
    NSEvent* ev = [NSEvent eventWithCGEvent:ce];
    CFRelease(ce);
    if (!ev) return false;
    NSView* hit = [v hitTest:loc];
    if (!hit) hit = v;
    [hit scrollWheel:ev];
    return true;
  } else if (in.type == "keydown" || in.type == "keyup") {
    NSString* chars = [NSString stringWithUTF8String:in.key.c_str()];
    if (!chars) chars = @"";
    NSEvent* ev = [NSEvent keyEventWithType:in.type == "keydown" ? NSEventTypeKeyDown : NSEventTypeKeyUp
                                   location:NSZeroPoint
                              modifierFlags:mods
                                  timestamp:ts
                               windowNumber:w.windowNumber
                                    context:nil
                                 characters:chars
                charactersIgnoringModifiers:chars
                                  isARepeat:NO
                                    keyCode:in.keycode];
    if (!w.isKeyWindow) [w makeKeyWindow];
    [NSApp postEvent:ev atStart:NO];
    return true;
  } else {
    return false;
  }
  if (type == NSEventTypeLeftMouseDown || type == NSEventTypeRightMouseDown) {
    // Un clic en una ventana que no es la activa solo la activaría: se activa antes.
    if (!w.isKeyWindow) [w makeKeyWindow];
  }
  NSEvent* ev = [NSEvent mouseEventWithType:type
                                   location:loc
                              modifierFlags:mods
                                  timestamp:ts
                               windowNumber:w.windowNumber
                                    context:nil
                                eventNumber:0
                                 clickCount:std::max(1, in.clicks)
                                   pressure:(type == NSEventTypeLeftMouseUp || type == NSEventTypeRightMouseUp) ? 0.0f : 1.0f];
  // Se encola como un evento real (no sendEvent directo): los plugins que siguen el arrastre
  // con su propio bucle (perillas, faders) leen los eventos siguientes de la cola.
  [NSApp postEvent:ev atStart:NO];
  return true;
}

bool find_editor_control(const Processor* p, double& x, double& y, double& width) {
  auto it = g_editors.find(p);
  if (it == g_editors.end()) return false;
  NSView* root = it->second->window.contentView;
  NSMutableArray<NSView*>* stack = [NSMutableArray arrayWithObject:root];
  while (stack.count) {
    NSView* v = stack.lastObject;
    [stack removeLastObject];
    if ([v isKindOfClass:[NSSlider class]] && !v.hidden) {
      const NSRect r = [v convertRect:v.bounds toView:root];
      x = r.origin.x;
      y = root.bounds.size.height - (r.origin.y + r.size.height / 2);
      width = r.size.width;
      return true;
    }
    for (NSView* sub in v.subviews) [stack addObject:sub];
  }
  return false;
}

}  // namespace dspaes::host

#endif
