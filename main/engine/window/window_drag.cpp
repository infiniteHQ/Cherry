#include "window_drag.hpp"

#include <SDL.h>

#if defined(SDL_VIDEO_DRIVER_X11) && !defined(_WIN32) && !defined(__APPLE__) && !defined(CHERRY_ENABLE_LINUXDRM)
#define CHERRY_X11_NATIVE_MOVE
#include <SDL_syswm.h>
#endif

namespace Cherry::WindowDrag {

#ifdef CHERRY_X11_NATIVE_MOVE
  namespace {
    struct X11Api {
      decltype(&::XInternAtom) InternAtom = nullptr;
      decltype(&::XGetWindowProperty) GetWindowProperty = nullptr;
      decltype(&::XQueryPointer) QueryPointer = nullptr;
      decltype(&::XSendEvent) SendEvent = nullptr;
      decltype(&::XUngrabPointer) UngrabPointer = nullptr;
      decltype(&::XFlush) Flush = nullptr;
      decltype(&::XFree) Free = nullptr;
      bool ok = false;

      X11Api() {
        void* lib = SDL_LoadObject("libX11.so.6");
        if (!lib)
          lib = SDL_LoadObject("libX11.so");
        if (!lib)
          return;
#define CHERRY_X11_LOAD(name) name = reinterpret_cast<decltype(name)>(SDL_LoadFunction(lib, "X" #name))
        CHERRY_X11_LOAD(InternAtom);
        CHERRY_X11_LOAD(GetWindowProperty);
        CHERRY_X11_LOAD(QueryPointer);
        CHERRY_X11_LOAD(SendEvent);
        CHERRY_X11_LOAD(UngrabPointer);
        CHERRY_X11_LOAD(Flush);
        CHERRY_X11_LOAD(Free);
#undef CHERRY_X11_LOAD
        ok = InternAtom && GetWindowProperty && QueryPointer && SendEvent && UngrabPointer && Flush && Free;
      }
    };

    const X11Api& Api() {
      static const X11Api api;
      return api;
    }

    struct MoveState {
      SDL_Window* window = nullptr;
      int pointerX = 0, pointerY = 0;
      int windowX = 0, windowY = 0;
      bool stalePointer = false;
      bool released = false;
      Uint32 releasedAt = 0;
    } g_Move;

    bool GetX11Window(SDL_Window* window, Display*& display, ::Window& xwindow) {
      SDL_SysWMinfo info;
      SDL_VERSION(&info.version);
      if (!window || !SDL_GetWindowWMInfo(window, &info) || info.subsystem != SDL_SYSWM_X11 || !Api().ok)
        return false;
      display = info.info.x11.display;
      xwindow = info.info.x11.window;
      return true;
    }

    bool QueryLeftButton(Display* display, ::Window xwindow, int& rootX, int& rootY, int& winX, int& winY) {
      ::Window root, child;
      unsigned int mask = 0;
      if (!Api().QueryPointer(display, xwindow, &root, &child, &rootX, &rootY, &winX, &winY, &mask))
        return false;
      return (mask & Button1Mask) != 0;
    }

    bool WindowManagerSupports(Display* display, Atom feature) {
      const Atom supported = Api().InternAtom(display, "_NET_SUPPORTED", False);
      Atom type = 0;
      int format = 0;
      unsigned long count = 0, remaining = 0;
      unsigned char* data = nullptr;
      if (Api().GetWindowProperty(
              display,
              DefaultRootWindow(display),
              supported,
              0,
              4096,
              False,
              XA_ATOM,
              &type,
              &format,
              &count,
              &remaining,
              &data) != Success ||
          !data)
        return false;

      bool found = false;
      const Atom* atoms = reinterpret_cast<const Atom*>(data);
      for (unsigned long i = 0; type == XA_ATOM && format == 32 && i < count; ++i) {
        if (atoms[i] == feature) {
          found = true;
          break;
        }
      }
      Api().Free(data);
      return found;
    }

  }  // namespace

  bool BeginNativeMove(SDL_Window* window) {
    Display* display = nullptr;
    ::Window xwindow = 0;
    if (!GetX11Window(window, display, xwindow))
      return false;

    const Atom moveResize = Api().InternAtom(display, "_NET_WM_MOVERESIZE", False);
    if (!WindowManagerSupports(display, moveResize))
      return false;

    int rootX = 0, rootY = 0, winX = 0, winY = 0;
    if (!QueryLeftButton(display, xwindow, rootX, rootY, winX, winY))
      return false;

    // The window manager will swallow the real button release. Send one to ourselves
    // now, so that neither SDL nor ImGui keep the button stuck down.
    XEvent release = {};
    release.xbutton.type = ButtonRelease;
    release.xbutton.display = display;
    release.xbutton.window = xwindow;
    release.xbutton.root = DefaultRootWindow(display);
    release.xbutton.x = winX;
    release.xbutton.y = winY;
    release.xbutton.x_root = rootX;
    release.xbutton.y_root = rootY;
    release.xbutton.button = Button1;
    release.xbutton.state = Button1Mask;
    release.xbutton.same_screen = True;
    Api().SendEvent(display, xwindow, False, ButtonReleaseMask, &release);

    // The window manager can only grab the pointer once we have let go of it.
    Api().UngrabPointer(display, CurrentTime);

    XEvent request = {};
    request.xclient.type = ClientMessage;
    request.xclient.window = xwindow;
    request.xclient.message_type = moveResize;
    request.xclient.format = 32;
    request.xclient.data.l[0] = rootX;
    request.xclient.data.l[1] = rootY;
    request.xclient.data.l[2] = 8;  // _NET_WM_MOVERESIZE_MOVE
    request.xclient.data.l[3] = Button1;
    request.xclient.data.l[4] = 1;  // source: normal application
    Api().SendEvent(display, DefaultRootWindow(display), False, SubstructureRedirectMask | SubstructureNotifyMask, &request);
    Api().Flush(display);

    g_Move = {};
    g_Move.window = window;
    g_Move.pointerX = rootX;
    g_Move.pointerY = rootY;
    SDL_GetWindowPosition(window, &g_Move.windowX, &g_Move.windowY);
    return true;
  }

  bool IsNativeMoveActive(SDL_Window* window) {
    Display* display = nullptr;
    ::Window xwindow = 0;
    if (!GetX11Window(window, display, xwindow) || g_Move.window != window)
      return false;

    int rootX = 0, rootY = 0, winX = 0, winY = 0;
    if (QueryLeftButton(display, xwindow, rootX, rootY, winX, winY)) {
      g_Move.released = false;
      return true;
    }

    if (!g_Move.released) {
      g_Move.released = true;
      g_Move.releasedAt = SDL_GetTicks();
    }

    // Let the window manager finish its drag before the window gets snapped.
    const Uint32 settleMs = g_Move.stalePointer ? 300 : 50;
    if (SDL_GetTicks() - g_Move.releasedAt < settleMs)
      return true;

    g_Move.window = nullptr;
    return false;
  }

  bool GetPointerPosition(SDL_Window* window, int& x, int& y) {
    Display* display = nullptr;
    ::Window xwindow = 0;
    if (!GetX11Window(window, display, xwindow))
      return false;

    int winX = 0, winY = 0;
    const bool held = QueryLeftButton(display, xwindow, x, y, winX, winY);

    if (held && g_Move.window == window && x == g_Move.pointerX && y == g_Move.pointerY) {
      int windowX = 0, windowY = 0;
      SDL_GetWindowPosition(window, &windowX, &windowY);
      if (windowX != g_Move.windowX || windowY != g_Move.windowY) {
        g_Move.stalePointer = true;
        x += windowX - g_Move.windowX;
        y += windowY - g_Move.windowY;
      }
    }
    return true;
  }

#else

  bool BeginNativeMove(SDL_Window*) {
    return false;
  }

  bool IsNativeMoveActive(SDL_Window*) {
    return false;
  }

  bool GetPointerPosition(SDL_Window*, int&, int&) {
    return false;
  }

#endif

}  // namespace Cherry::WindowDrag
