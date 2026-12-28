#pragma once

struct SDL_Window;

namespace Cherry::WindowDrag {

  bool BeginNativeMove(SDL_Window* window);
  bool IsNativeMoveActive(SDL_Window* window);
  bool GetPointerPosition(SDL_Window* window, int& x, int& y);

}  // namespace Cherry::WindowDrag