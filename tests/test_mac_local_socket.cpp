// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_local_socket.h"
#include <cassert>
#include <string>
#include <unistd.h>

using namespace idroid::macsocket;

int main() {
  static_assert(temporary(logical("/System/Volumes/Data/private/var/tmp/Example/SingletonSocket")));
  static_assert(temporary(logical("/private/tmp/.com.example/SingletonSocket")));
  static_assert(temporary("/var/folders/ab/12345678901234567890123456789_/T/app/ipc"));
  for (auto path : {"/tmp", "/tmp/", "/tmp/..", "/tmp/../run/X", "/tmp/a//b", "/tmp/a/.",
                    "/tmp2/X", "/private/var/run/socket", "/var/folders/ab/no/T/user",
                    "/var/folders/ab/12345678901234567890123456789_/C/app/socket",
                    "/var/folders/ab/1234567890123456789012345678/T/sock", "/Volumes/Host/tmp/x",
                    "/System/Volumes/DataElse/tmp/X", "/dev/socket", "tmp/socket", ""})
    assert(!temporary(logical(path)));
  static_assert(application_support("/Users/mine-test/Library/Application Support/App/sock"));
  static_assert(!application_support("/Users/other/Library/Application Support/App/sock"));
  static_assert(!application_support("/Users/mine-test/Library/Group Containers/foo/bar"));
  constexpr auto home = "/Users/mine-test/Library/Containers/org.example/Data";
  static_assert(own_data("/Users/mine-test/Library/Containers/org.example/Data/tmp/sock", home));
  static_assert(!own_data("/Users/mine-test/Library/Containers/org.example2/Data/tmp/sock", home));
  static_assert(!own_data("/Users/mine-test/Library/Containers/org.example/Data/../x", home));
  static_assert(launch_listener(logical("/private/var/run/com.apple.launchd.FnbLlcxuFo/Listeners")));
  static_assert(!launch_listener("/var/run/com.apple.launchd.FnbLlcxuF/Listeners"));
  static_assert(!launch_listener("/var/run/com.apple.launchd.FnbLlcxuF./Listeners"));
  static_assert(!launch_listener("/var/run/com.apple.launchd.FnbLlcxuFo/Listeners/extra"));

  for (int type : {SOCK_STREAM, SOCK_DGRAM}) {
    int s[2], count = -1;
    assert(!socketpair(AF_UNIX, type, 0, s));
    assert(!readable(s[1], count) && count == 0);
    assert(write(s[0], "hello", 5) == 5);
    assert(!readable(s[1], count) && count == 5);
    char data[8];
    assert(read(s[1], data, 2) == 2);
    if (type == SOCK_STREAM) {
      assert(!readable(s[1], count) && count == 3);
      assert(read(s[1], data + 2, 3) == 3 && string_view(data, 5) == "hello");
    }
    assert(!readable(s[1], count) && count == 0);
    std::string message(18500, 'a');
    assert(write(s[0], message.data(), message.size()) == ssize_t(message.size()));
    assert(write(s[0], "end", 3) == 3);
    assert(!readable(s[1], count) && count == (type == SOCK_STREAM ? 18503 : 18500));
    std::string output(message.size(), 'b');
    assert(read(s[1], output.data(), output.size()) == ssize_t(output.size()) && output == message);
    assert(!readable(s[1], count) && count == 3);
    assert(read(s[1], data, 3) == 3 && string_view(data, 3) == "end");
    close(s[0]);
    close(s[1]);
  }
}
