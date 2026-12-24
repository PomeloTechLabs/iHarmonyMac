// SPDX-License-Identifier: GPL-3.0-or-later
// Compare the Darwin SDK stream ABI with a matching ARM64 libc++.
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <exception>
#include <iostream>
#include <mach-o/dyld.h>
#include <sstream>
#include <stdexcept>
#include <thread>

// C++ ABI data symbols imported by this probe. Only report their supplying
// images, without dereferencing the tables or depending on their layout.
extern "C" const char stream_table[] asm("__ZTVNSt3__119basic_ostringstreamIcNS_11char_traitsIcEENS_9allocatorIcEEEE");
extern "C" const char stream_vtt[] asm("__ZTTNSt3__119basic_ostringstreamIcNS_11char_traitsIcEENS_9allocatorIcEEEE");
static void provider(const char* name, const void* address) {
  Dl_info info{};
  const char* file = dladdr(address, &info) ? info.dli_fname : nullptr;
  std::printf("%s=%s\n", name, file ? file : "?");
}

int main(int argc, char** argv) {
  setbuf(stdout, nullptr);
  for (unsigned i = 0; i < _dyld_image_count(); ++i) {
    const char* image = _dyld_get_image_name(i);
    if (image && (std::strstr(image, "libc++") || std::strstr(image, "libmine_")))
      std::printf("runtime=%s\n", image);
  }
  if (argc == 2 && !std::strcmp(argv[1], "display")) {
    // Load the public framework before touching streams to distinguish
    // framework initialization from a C++ library call in this executable.
    std::puts("loading CoreGraphics");
    auto *graphics = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics",
                            RTLD_NOW | RTLD_LOCAL);
    if (!graphics) { std::puts(dlerror()); return 5; }
    auto main_display = reinterpret_cast<unsigned (*)()>(dlsym(graphics, "CGMainDisplayID"));
    if (!main_display) { std::puts(dlerror()); return 6; }
    unsigned display = main_display();
    std::printf("display=%u\n", display);
    if (!display) return 7;
  }
  provider("ostream_vtable", stream_table);
  provider("ostream_vtt", stream_vtt);
  provider("cout", &std::cout);
  std::ostringstream stream;
  stream << "Mine " << 42;
  std::printf("stream=%s\n", stream.str().c_str());
  if (stream.str() != "Mine 42") return 1;
  std::cout << "stdout=" << 42 << std::endl;
  std::string result;
  std::thread child([&] {
    std::ostringstream text;
    text << 12 << ':' << 34;
    result = text.str();
  });
  child.join();
  std::printf("worker=%s\n", result.c_str());
  if (result != "12:34") return 2;
  if (argc == 2 && !std::strcmp(argv[1], "throw")) {
    std::exception_ptr error;
    std::thread worker([&] {
      try {
        // The range error originates in the library, across the image
        // boundary in the shared build, and is rethrown by the main thread.
        std::string("abc").substr(7);
      } catch (...) {
        error = std::current_exception();
      }
    });
    worker.join();
    if (!error) return 4;
    try {
      std::rethrow_exception(error);
    } catch (const std::out_of_range&) {
      std::puts("worker exception rethrown");
    }
    try {
      throw std::runtime_error("ok");
    } catch (const std::exception& e) {
      std::printf("caught=%s\n", e.what());
      return std::strcmp(e.what(), "ok") != 0;
    }
    return 3;
  }
  return 0;
}
