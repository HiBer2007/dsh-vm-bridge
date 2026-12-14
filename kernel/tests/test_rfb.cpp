// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "backends/common.hpp"
#include "core/backends.hpp"
#include "core/paths.hpp"
#include "core/store.hpp"
#include "rfb/client.hpp"
#include "rfb/keysym.hpp"
#include "rfb/server.hpp"
#include "util/error.hpp"
#include "util/png.hpp"
#include "util/text.hpp"

using namespace vmb;
using namespace vmb::rfb;

namespace {

// Client and test server in one process, so the real TCP/protocol path is
// exercised without a hypervisor.
struct RfbPair {
  TestServer server;
  Client client;

  RfbPair(int width = 32, int height = 24, std::uint8_t seed = 0x33)
      : server(width, height, 4, seed) {
    server.start();
    client.connect("127.0.0.1", server.port(), 3000);
    client.handshake();
  }

  ~RfbPair() {
    client.close();
    server.stop();
  }
};

std::filesystem::path temp_dir(const char* prefix) {
  const auto dir = std::filesystem::temp_directory_path() / (std::string(prefix) + text::new_id(8));
  std::filesystem::create_directories(dir);
  return dir;
}

}  // namespace

TEST_CASE("keysym: characters, names and function keys") {
  CHECK(keysym_for_char('a') == static_cast<std::uint32_t>('a'));
  CHECK(keysym_for_char('\n') == kKeyReturn);
  CHECK(keysym_for_char('\t') == kKeyTab);
  CHECK_FALSE(keysym_for_char('\x01').has_value());

  CHECK(keysym_for_name("enter") == kKeyReturn);
  CHECK(keysym_for_name("Esc") == kKeyEscape);
  CHECK(keysym_for_name("left") == kKeyLeft);
  CHECK(keysym_for_name("space") == static_cast<std::uint32_t>(' '));
  CHECK(keysym_for_name("f5") == 0xFFBE + 4);
  CHECK_FALSE(keysym_for_name("nosuchkey").has_value());
}

TEST_CASE("keysym: combos parse modifiers and the final key") {
  const auto combo = parse_combo("ctrl+alt+del");
  REQUIRE(combo.has_value());
  CHECK(combo->modifiers == std::vector<std::string>{"ctrl", "alt"});
  CHECK(combo->key == "del");

  const auto simple = parse_combo("ctrl+s");
  REQUIRE(simple.has_value());
  CHECK(simple->modifiers.size() == 1);
  CHECK(simple->key == "s");

  CHECK_FALSE(parse_combo("").has_value());
  CHECK_FALSE(parse_combo("ctrl+").has_value());
}

TEST_CASE("rfb: capture decodes the server framebuffer") {
  RfbPair pair(32, 24, 0x33);

  CHECK(pair.client.width() == 32);
  CHECK(pair.client.height() == 24);
  CHECK(pair.server.client_connected());

  const ScreenFrame frame = pair.client.capture();
  REQUIRE(frame.valid());
  CHECK(frame.width == 32);
  CHECK(frame.height == 24);

  const ScreenFrame expected = make_test_frame(32, 24, 0x33);
  std::uint8_t expected_b = 0;
  std::uint8_t actual_b = 0;
  for (int y = 0; y < 24; y += 6) {
    for (int x = 0; x < 32; x += 6) {
      expected.get(x, y, &expected_b, nullptr, nullptr);
      frame.get(x, y, &actual_b, nullptr, nullptr);
      CHECK(actual_b == expected_b);
    }
  }

  // The gradient must survive the round trip: right edge is red-heavy.
  std::uint8_t red_left = 0;
  std::uint8_t red_right = 0;
  frame.get(0, 12, nullptr, nullptr, &red_left);
  frame.get(31, 12, nullptr, nullptr, &red_right);
  CHECK(red_right > red_left);

  // Alpha is forced to opaque by the decoder.
  std::uint8_t alpha = 0;
  frame.get(10, 10, nullptr, nullptr, nullptr, &alpha);
  CHECK(alpha == 255);
}

TEST_CASE("rfb: pointer and button events reach the server") {
  RfbPair pair;
  pair.client.pointer(5, 7, 0);
  pair.client.pointer(5, 7, button_mask(MouseButton::Left));
  pair.client.pointer(5, 7, 0);

  // Give the server thread a moment to drain the socket.
  for (int i = 0; i < 50; ++i) {
    if (pair.server.pointer_events().size() >= 3) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  const auto events = pair.server.pointer_events();
  REQUIRE(events.size() >= 3);
  CHECK(events[0].x == 5);
  CHECK(events[0].y == 7);
  CHECK(events[0].mask == 0);
  CHECK(events[1].mask == static_cast<std::uint8_t>(MouseButton::Left));
  CHECK(events[2].mask == 0);
}

TEST_CASE("rfb: click emits move, press and release") {
  RfbPair pair;
  pair.client.click(11, 13, MouseButton::Right);
  for (int i = 0; i < 50; ++i) {
    if (pair.server.pointer_events().size() >= 3) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  const auto events = pair.server.pointer_events();
  REQUIRE(events.size() >= 3);
  CHECK(events[1].mask == static_cast<std::uint8_t>(MouseButton::Right));
  CHECK(events[1].x == 11);
  CHECK(events[1].y == 13);
}

TEST_CASE("rfb: typing upper-case letters sends shift") {
  RfbPair pair;
  pair.client.type_text("Ab");
  for (int i = 0; i < 100; ++i) {
    if (pair.server.key_events().size() >= 6) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  const auto keys = pair.server.key_events();
  REQUIRE(keys.size() >= 6);
  CHECK(keys[0].keysym == kKeyShiftLeft);
  CHECK(keys[0].down);
  CHECK(keys[1].keysym == static_cast<std::uint32_t>('A'));
  CHECK(keys[1].down);
  CHECK(keys[2].down == false);
  CHECK(keys[3].keysym == kKeyShiftLeft);
  CHECK(keys[3].down == false);
  CHECK(keys[4].keysym == static_cast<std::uint32_t>('b'));
}

TEST_CASE("rfb: combos press modifiers around the key") {
  RfbPair pair;
  pair.client.send_combo("ctrl+s");
  for (int i = 0; i < 100; ++i) {
    if (pair.server.key_events().size() >= 4) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  const auto keys = pair.server.key_events();
  REQUIRE(keys.size() >= 4);
  CHECK(keys[0].keysym == kKeyControlLeft);
  CHECK(keys[0].down);
  CHECK(keys[1].keysym == static_cast<std::uint32_t>('s'));
  CHECK(keys[1].down);
  CHECK(keys[2].keysym == static_cast<std::uint32_t>('s'));
  CHECK(keys[2].down == false);
  CHECK(keys[3].keysym == kKeyControlLeft);
  CHECK(keys[3].down == false);
}

TEST_CASE("rfb: unknown combo keys are rejected") {
  RfbPair pair;
  CHECK_THROWS_AS(pair.client.send_combo("ctrl+nosuchkey"), Error);
  CHECK_THROWS_AS(pair.client.type_text("\x01"), Error);
}

TEST_CASE("png: encoded file carries the signature and the frame size") {
  const auto dir = temp_dir("vmbridge-png-");
  const auto path = dir / "frame.png";
  const ScreenFrame frame = make_test_frame(48, 32, 0x11);
  const std::size_t bytes = png::write_png(path, frame);
  CHECK(bytes > 0);
  CHECK(std::filesystem::exists(path));

  std::ifstream in(path, std::ios::binary);
  std::vector<unsigned char> header(33);
  in.read(reinterpret_cast<char*>(header.data()), static_cast<std::streamsize>(header.size()));
  REQUIRE(in.gcount() == static_cast<std::streamsize>(header.size()));

  const unsigned char signature[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  for (int i = 0; i < 8; ++i) CHECK(header[static_cast<std::size_t>(i)] == signature[i]);
  CHECK(header[12] == 'I');
  CHECK(header[13] == 'H');
  CHECK(header[14] == 'D');
  CHECK(header[15] == 'R');

  const std::uint32_t width = (static_cast<std::uint32_t>(header[16]) << 24) |
                              (static_cast<std::uint32_t>(header[17]) << 16) |
                              (static_cast<std::uint32_t>(header[18]) << 8) |
                              static_cast<std::uint32_t>(header[19]);
  const std::uint32_t height = (static_cast<std::uint32_t>(header[20]) << 24) |
                               (static_cast<std::uint32_t>(header[21]) << 16) |
                               (static_cast<std::uint32_t>(header[22]) << 8) |
                               static_cast<std::uint32_t>(header[23]);
  CHECK(width == 48);
  CHECK(height == 32);

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST_CASE("png: refuses an invalid frame") {
  const auto dir = temp_dir("vmbridge-png-bad-");
  ScreenFrame empty;
  CHECK_THROWS_AS(png::write_png(dir / "bad.png", empty), Error);
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST_CASE("mock backend: screen capture is a real RFB round trip") {
  const auto dir = temp_dir("vmbridge-screen-");
  Paths paths = Paths::resolve(path_to_utf8(dir));
  paths.ensure_directories();
  Store store(paths.state_db);
  BackendEnv env{&paths, &store};

  std::unique_ptr<Backend> backend = make_mock_backend();
  backend->bind(env);
  CHECK(backend->supports_screen());

  VmSpec spec;
  spec.name = "screen-target";
  const std::string ref = backend->create(env, spec);

  const ScreenFrame frame = backend->screenshot(env, ref);
  REQUIRE(frame.valid());
  CHECK(frame.width == 320);
  CHECK(frame.height == 240);

  std::uint8_t red_left = 0;
  std::uint8_t red_right = 0;
  frame.get(0, 120, nullptr, nullptr, &red_left);
  frame.get(319, 120, nullptr, nullptr, &red_right);
  CHECK(red_right > red_left);

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST_CASE("mock backend: input events are recorded") {
  const auto dir = temp_dir("vmbridge-input-");
  Paths paths = Paths::resolve(path_to_utf8(dir));
  paths.ensure_directories();
  Store store(paths.state_db);
  BackendEnv env{&paths, &store};

  std::unique_ptr<Backend> backend = make_mock_backend();
  backend->bind(env);

  VmSpec spec;
  spec.name = "input-target";
  const std::string ref = backend->create(env, spec);

  InputEvent move;
  move.kind = InputEvent::Kind::Move;
  move.x = 12;
  move.y = 34;
  backend->send_input(env, ref, move);

  InputEvent text;
  text.kind = InputEvent::Kind::Text;
  text.text = "hello";
  backend->send_input(env, ref, text);

  std::ifstream in(paths.mock_dir / (ref + ".json"));
  const std::string content((std::istreambuf_iterator<char>(in)),
                            std::istreambuf_iterator<char>());
  const Json document = Json::parse(content);
  REQUIRE(document.contains("inputs"));
  REQUIRE(document["inputs"].size() == 2);
  CHECK(document["inputs"][0]["kind"] == "move");
  CHECK(document["inputs"][0]["x"] == 12);
  CHECK(document["inputs"][0]["y"] == 34);
  CHECK(document["inputs"][1]["kind"] == "text");
  CHECK(document["inputs"][1]["text"] == "hello");

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST_CASE("mock backend: connect info names the mock transport") {
  const auto dir = temp_dir("vmbridge-conn-");
  Paths paths = Paths::resolve(path_to_utf8(dir));
  paths.ensure_directories();
  Store store(paths.state_db);
  BackendEnv env{&paths, &store};

  std::unique_ptr<Backend> backend = make_mock_backend();
  backend->bind(env);
  VmSpec spec;
  spec.name = "conn-target";
  const std::string ref = backend->create(env, spec);

  const Json info = backend->connect_info(env, ref);
  CHECK(info["kind"] == "mock");
  CHECK(info.contains("note"));

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}
