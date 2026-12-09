// tests/stb_impl.cpp
//
// Provides the stb_image implementation for test binaries.
//
// libspritz.a's scene.o needs stbi_loadf (HDR backgrounds), and material.o
// needs Scene's refraction helpers, so linking any test that uses a Material
// pulls scene.o in. The main binary resolves this through imageio.h (which
// main.cpp includes); tests don't link main.o, so they need their own copy.
// Keep exactly one TU per test binary defining the implementation.

#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>