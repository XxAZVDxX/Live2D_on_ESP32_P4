/* Compile-time flag: is a Live2D model baked into the application?
 *
 * The built-in model is optional and belongs to the *application*, not to this
 * component: the generated asset is a few hundred KB of C and is normally not
 * tracked in git. Drop the converter's "Bake for firmware" output
 * (hiyori_data.c / hiyori_data.h) into your app's include path and it is picked
 * up automatically — no source change needed.
 *
 * When no such header is reachable the firmware compiles without a baked-in
 * model and simply starts with none loaded, the same state the renderer already
 * enters when a saved SD model fails to load.
 */
#pragma once

#if defined(__has_include)
#  if __has_include("live2d/hiyori_data/hiyori_data.h")
#    define L2D_HAVE_EMBEDDED_MODEL 1
#  elif __has_include("hiyori_data.h")
#    define L2D_HAVE_EMBEDDED_MODEL 1
#  else
#    define L2D_HAVE_EMBEDDED_MODEL 0
#  endif
#else
#  define L2D_HAVE_EMBEDDED_MODEL 0
#endif
