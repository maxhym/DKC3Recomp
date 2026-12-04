/* Android presenter: the same interface as desktop_present_sdl.c, drawn with
 * OpenGL ES 2 (phones have no desktop OpenGL). The frame is letterboxed as on
 * the desktop, the touch pad is drawn over it, then the in-game menu. The
 * reconstruct upscaler is desktop-only; nearest and bilinear remain. */
#include "desktop_present_sdl.h"

#include "android_touch.h"
#include "desktop_launcher.h"
#include "desktop_viewport.h"

#include <SDL.h>
#include <GLES2/gl2.h>

#include <stdio.h>
#include <string.h>

static GLuint s_program;
static GLint s_attr_pos = -1;
static GLint s_attr_uv = -1;
static GLint s_uniform_source = -1;

static void SetError(char *error, size_t capacity, const char *message) {
  if (error && capacity) (void)snprintf(error, capacity, "%s", message);
}

static GLuint Compile(GLenum kind, const char *source) {
  GLuint shader = glCreateShader(kind);
  glShaderSource(shader, 1, &source, NULL);
  glCompileShader(shader);
  GLint ok = 0;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    glDeleteShader(shader);
    return 0;
  }
  return shader;
}

static bool BuildProgram(void) {
  /* The frame arrives as BGRA bytes and is uploaded as RGBA (GL_BGRA is an
   * optional extension on ES 2): the shader swaps red and blue back. */
  static const char *kVertex =
      "attribute vec2 pos;\n"
      "attribute vec2 uv;\n"
      "varying vec2 v_uv;\n"
      "void main() { v_uv = uv; gl_Position = vec4(pos, 0.0, 1.0); }\n";
  static const char *kFragment =
      "precision mediump float;\n"
      "uniform sampler2D source;\n"
      "varying vec2 v_uv;\n"
      "void main() { gl_FragColor = vec4(texture2D(source, v_uv).bgr, 1.0); }\n";
  GLuint vs = Compile(GL_VERTEX_SHADER, kVertex);
  GLuint fs = Compile(GL_FRAGMENT_SHADER, kFragment);
  if (!vs || !fs) return false;
  s_program = glCreateProgram();
  glAttachShader(s_program, vs);
  glAttachShader(s_program, fs);
  glLinkProgram(s_program);
  glDeleteShader(vs);
  glDeleteShader(fs);
  GLint ok = 0;
  glGetProgramiv(s_program, GL_LINK_STATUS, &ok);
  if (!ok) {
    glDeleteProgram(s_program);
    s_program = 0;
    return false;
  }
  s_attr_pos = glGetAttribLocation(s_program, "pos");
  s_attr_uv = glGetAttribLocation(s_program, "uv");
  s_uniform_source = glGetUniformLocation(s_program, "source");
  return true;
}

bool Dkc3SdlPresenterInit(Dkc3SdlPresenter *presenter, int window_scale,
                          int fullscreen, bool hidden, bool linear_filter,
                          int source_width, int source_height,
                          char *error, size_t error_capacity) {
  (void)window_scale;
  (void)fullscreen;
  if (!presenter || source_width <= 0 || source_height <= 0) {
    SetError(error, error_capacity, "invalid SDL presenter settings");
    return false;
  }
  memset(presenter, 0, sizeof *presenter);
  (void)SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK,
                            SDL_GL_CONTEXT_PROFILE_ES);
  (void)SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
  (void)SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
  (void)SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
  /* Landscape only: the game and the pad are laid out for it. */
  (void)SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
  Uint32 flags = SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN |
                 SDL_WINDOW_ALLOW_HIGHDPI;
  flags |= hidden ? SDL_WINDOW_HIDDEN : SDL_WINDOW_SHOWN;
  SDL_Window *window = SDL_CreateWindow(DKC3_PRODUCT_TITLE, 0, 0, 0, 0, flags);
  if (!window) {
    SetError(error, error_capacity, SDL_GetError());
    return false;
  }
  SDL_GLContext context = SDL_GL_CreateContext(window);
  if (!context || SDL_GL_MakeCurrent(window, context) != 0) {
    SetError(error, error_capacity, SDL_GetError());
    if (context) SDL_GL_DeleteContext(context);
    SDL_DestroyWindow(window);
    return false;
  }
  presenter->vsync_status = SDL_GL_SetSwapInterval(1) == 0
                                ? kDkc3DesktopVsyncEnabled
                                : kDkc3DesktopVsyncUnsupported;
  if (!BuildProgram()) {
    SetError(error, error_capacity, "OpenGL ES shader compilation failed");
    SDL_GL_DeleteContext(context);
    SDL_DestroyWindow(window);
    return false;
  }
  GLuint texture = 0;
  glGenTextures(1, &texture);
  glBindTexture(GL_TEXTURE_2D, texture);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glBindTexture(GL_TEXTURE_2D, 0);
  const GLubyte *version = glGetString(GL_VERSION);
  (void)snprintf(presenter->backend, sizeof presenter->backend,
                 "SDL2/%s", version ? (const char *)version : "OpenGL ES");
  presenter->window = window;
  presenter->gl_context = context;
  presenter->texture = texture;
  presenter->linear_filter = linear_filter;
  presenter->upscaler = linear_filter ? kDkc3UpscalerBilinear
                                      : kDkc3UpscalerNearest;
  return true;
}

bool Dkc3SdlPresenterPresent(Dkc3SdlPresenter *presenter,
                             const uint8_t *pixels, int source_width,
                             int source_height,
                             Dkc3SdlOverlayDraw overlay_draw,
                             void *overlay_user) {
  if (!presenter || !presenter->window || !presenter->gl_context ||
      !pixels || source_width <= 0 || source_height <= 0)
    return false;
  SDL_Window *window = (SDL_Window *)presenter->window;
  if (SDL_GL_MakeCurrent(window, (SDL_GLContext)presenter->gl_context) != 0)
    return false;
  int width = 0, height = 0;
  SDL_GL_GetDrawableSize(window, &width, &height);
  Dkc3DesktopViewport viewport;
  if (!Dkc3DesktopComputeViewport(width, height, source_width, source_height,
                                  &viewport))
    return true;
  glViewport(0, 0, width, height);
  glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);
  glViewport(viewport.x, height - viewport.y - viewport.height,
             viewport.width, viewport.height);
  glDisable(GL_BLEND);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, presenter->texture);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  if (presenter->texture_width != source_width ||
      presenter->texture_height != source_height) {
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, source_width, source_height, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    presenter->texture_width = source_width;
    presenter->texture_height = source_height;
  } else {
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, source_width, source_height,
                    GL_RGBA, GL_UNSIGNED_BYTE, pixels);
  }
  GLint sampling = presenter->linear_filter ? GL_LINEAR : GL_NEAREST;
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, sampling);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, sampling);
  static const float kQuad[16] = {
      -1.0f, -1.0f, 0.0f, 1.0f,  1.0f, -1.0f, 1.0f, 1.0f,
      -1.0f,  1.0f, 0.0f, 0.0f,  1.0f,  1.0f, 1.0f, 0.0f};
  glUseProgram(s_program);
  glUniform1i(s_uniform_source, 0);
  glBindBuffer(GL_ARRAY_BUFFER, 0);
  glEnableVertexAttribArray((GLuint)s_attr_pos);
  glEnableVertexAttribArray((GLuint)s_attr_uv);
  glVertexAttribPointer((GLuint)s_attr_pos, 2, GL_FLOAT, GL_FALSE,
                        4 * sizeof(float), kQuad);
  glVertexAttribPointer((GLuint)s_attr_uv, 2, GL_FLOAT, GL_FALSE,
                        4 * sizeof(float), kQuad + 2);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glDisableVertexAttribArray((GLuint)s_attr_pos);
  glDisableVertexAttribArray((GLuint)s_attr_uv);
  glUseProgram(0);
  glBindTexture(GL_TEXTURE_2D, 0);
  SnesTouchDraw(width, height);
  if (overlay_draw) {
    glViewport(0, 0, width, height);
    overlay_draw(overlay_user, width, height);
  }
  SDL_GL_SwapWindow(window);
  return true;
}

int Dkc3SdlPresenterSetUpscaler(Dkc3SdlPresenter *presenter, int upscaler,
                                int mode, float strength, float softness,
                                float shading) {
  (void)mode;
  (void)strength;
  (void)softness;
  (void)shading;
  if (!presenter) return kDkc3UpscalerNearest;
  if (upscaler != kDkc3UpscalerBilinear) upscaler = kDkc3UpscalerNearest;
  presenter->upscaler = upscaler;
  presenter->linear_filter = upscaler == kDkc3UpscalerBilinear;
  return upscaler;
}

const char *Dkc3SdlPresenterUpscalerName(int upscaler) {
  switch (upscaler) {
    case kDkc3UpscalerBilinear: return "bilinear";
    case kDkc3UpscalerReconstruct: return "reconstruct";
    default: return "nearest";
  }
}

bool Dkc3SdlPresenterUpscalerFromName(const char *name, int *upscaler) {
  if (!name || !upscaler) return false;
  if (strcmp(name, "nearest") == 0 || strcmp(name, "0") == 0) {
    *upscaler = kDkc3UpscalerNearest;
    return true;
  }
  if (strcmp(name, "bilinear") == 0 || strcmp(name, "linear") == 0 ||
      strcmp(name, "1") == 0) {
    *upscaler = kDkc3UpscalerBilinear;
    return true;
  }
  if (strcmp(name, "reconstruct") == 0 || strcmp(name, "2") == 0) {
    *upscaler = kDkc3UpscalerReconstruct;
    return true;
  }
  return false;
}

void Dkc3SdlPresenterDrawableSize(Dkc3SdlPresenter *presenter, int *width,
                                  int *height) {
  if (width) *width = 0;
  if (height) *height = 0;
  if (!presenter || !presenter->window) return;
  SDL_GL_GetDrawableSize((SDL_Window *)presenter->window, width, height);
}

void Dkc3SdlPresenterArmCapture(Dkc3SdlPresenter *presenter, uint8_t *rgb,
                                int width, int height) {
  /* Captures are a desktop diagnostic; none is taken here. */
  (void)rgb;
  (void)width;
  (void)height;
  if (presenter) presenter->capture_done = true;
}

void Dkc3SdlPresenterSetTitle(Dkc3SdlPresenter *presenter,
                              const char *title) {
  (void)presenter;
  (void)title;
}

bool Dkc3SdlPresenterSetFullscreen(Dkc3SdlPresenter *presenter,
                                   bool fullscreen) {
  (void)fullscreen;
  return presenter && presenter->window;
}

bool Dkc3SdlPresenterIsFullscreen(const Dkc3SdlPresenter *presenter) {
  return presenter && presenter->window;
}

const char *Dkc3SdlPresenterBackend(const Dkc3SdlPresenter *presenter) {
  return presenter && presenter->backend[0] ? presenter->backend : "SDL2";
}

Dkc3DesktopVsyncStatus Dkc3SdlPresenterVsyncStatus(
    const Dkc3SdlPresenter *presenter) {
  return presenter ? presenter->vsync_status
                   : kDkc3DesktopVsyncUnsupported;
}

void *Dkc3SdlPresenterNativeWindow(const Dkc3SdlPresenter *presenter) {
  (void)presenter;
  return NULL;
}

bool Dkc3SdlPresenterUsesSoftwarePacing(const Dkc3SdlPresenter *presenter) {
  (void)presenter;
  return false;
}

void Dkc3SdlPresenterDestroy(Dkc3SdlPresenter *presenter) {
  if (!presenter) return;
  if (presenter->window && presenter->gl_context)
    (void)SDL_GL_MakeCurrent((SDL_Window *)presenter->window,
                            (SDL_GLContext)presenter->gl_context);
  SnesTouchDestroy();
  if (presenter->texture) glDeleteTextures(1, &presenter->texture);
  if (s_program) glDeleteProgram(s_program);
  s_program = 0;
  if (presenter->gl_context)
    SDL_GL_DeleteContext((SDL_GLContext)presenter->gl_context);
  if (presenter->window) SDL_DestroyWindow((SDL_Window *)presenter->window);
  memset(presenter, 0, sizeof *presenter);
}
