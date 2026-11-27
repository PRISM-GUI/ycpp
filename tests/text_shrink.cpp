// Scratch replay of /tmp/opencode/gen_text_trace.mjs output: a linear script of the updates Yjs
// emitted, each with the text every peer must show right after it. Not registered as a test.
// Usage: text_shrink <trace.json> [--all]
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/json.hpp"
#include "ycpp/text.hpp"

using namespace ycpp;

namespace {

struct Action {
  std::size_t peer = 0;
  std::vector<byte> update;
  std::string update_hex;
  std::vector<std::string> expect;
};

std::string read_file(const std::string& path) {
  std::FILE* file = std::fopen(path.c_str(), "rb");
  if (file == nullptr) {
    std::fprintf(stderr, "cannot open %s\n", path.c_str());
    std::exit(1);
  }
  std::string text;
  char chunk[4096];
  std::size_t read = 0;
  while ((read = std::fread(chunk, 1, sizeof(chunk), file)) != 0) {
    text.append(chunk, read);
  }
  std::fclose(file);
  return text;
}

std::vector<byte> from_hex(std::string_view text) {
  auto digit = [](char value) -> std::uint8_t {
    if (value >= '0' && value <= '9') {
      return static_cast<std::uint8_t>(value - '0');
    }
    if (value >= 'a' && value <= 'f') {
      return static_cast<std::uint8_t>(value - 'a' + 10);
    }
    return 0;
  };
  std::vector<byte> bytes;
  bytes.reserve(text.size() / 2);
  for (std::size_t index = 0; index + 1 < text.size(); index += 2) {
    bytes.push_back(static_cast<byte>(digit(text[index]) * 16 + digit(text[index + 1])));
  }
  return bytes;
}

std::string from_hex_text(std::string_view text) {
  const std::vector<byte> bytes = from_hex(text);
  return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

std::string to_hex(std::span<const byte> bytes) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string text;
  text.reserve(bytes.size() * 2);
  for (const byte value : bytes) {
    text.push_back(digits[value >> 4]);
    text.push_back(digits[value & 0x0f]);
  }
  return text;
}

const Any& field(const Any& value, std::string_view key) {
  for (const auto& entry : value.as_map().entries) {
    if (entry.first == key) {
      return entry.second;
    }
  }
  std::fprintf(stderr, "missing field %s\n", std::string(key).c_str());
  std::exit(1);
}

std::string escape(std::string_view text) {
  std::string out;
  for (const char value : text) {
    const auto unit = static_cast<unsigned char>(value);
    if (unit >= 0x20 && unit < 0x7f) {
      out.push_back(value);
    } else {
      char buffer[8];
      std::snprintf(buffer, sizeof(buffer), "\\x%02x", unit);
      out.append(buffer);
    }
  }
  return out;
}

std::vector<Action> load_session(const Any& session) {
  std::vector<Action> actions;
  for (const Any& entry : field(session, "actions").as_array().items) {
    Action action;
    action.peer = static_cast<std::size_t>(field(entry, "peer").as_integer());
    action.update_hex = field(entry, "update").as_string();
    action.update = from_hex(action.update_hex);
    for (const Any& expect : field(entry, "expect").as_array().items) {
      action.expect.push_back(from_hex_text(expect.as_string()));
    }
    actions.push_back(std::move(action));
  }
  return actions;
}

void exchange(std::vector<Doc>& docs);

std::size_t peer_count(const std::vector<Action>& actions) {
  std::size_t peers = 0;
  for (const Action& action : actions) {
    if (action.expect.size() > peers) {
      peers = action.expect.size();
    }
  }
  return peers;
}

// True when every peer accepted its updates, one full exchange happened, and the peers still
// disagree on the text: the property the reducer keeps.
bool settled_diverges(const std::vector<Action>& actions, bool gc) {
  const std::size_t peers = peer_count(actions);
  if (peers < 2 || actions.empty()) {
    return false;  // nothing to disagree about; `docs.front()` would be undefined
  }
  std::vector<Doc> docs;
  for (std::size_t peer = 0; peer < peers; ++peer) {
    docs.emplace_back(900 + peer, gc);
  }
  for (const Action& action : actions) {
    if (!docs[action.peer].apply_update(action.update).has_value()) {
      return false;
    }
  }
  exchange(docs);
  const std::string first = docs.front().text("root").to_string();
  for (Doc& doc : docs) {
    if (doc.text("root").to_string() != first) {
      return true;
    }
  }
  return false;
}

std::vector<Action> shrink(std::vector<Action> actions, bool gc) {
  std::size_t granularity = 2;
  while (actions.size() >= 2) {
    const std::size_t chunk = (actions.size() + granularity - 1) / granularity;
    bool reduced = false;
    for (std::size_t start = 0; start < actions.size(); start += chunk) {
      std::vector<Action> candidate;
      for (std::size_t index = 0; index < actions.size(); ++index) {
        if (index < start || index >= start + chunk) {
          candidate.push_back(actions[index]);
        }
      }
      if (!candidate.empty() && settled_diverges(candidate, gc)) {
        actions = std::move(candidate);
        granularity = granularity > 2 ? granularity - 1 : 2;
        reduced = true;
        break;
      }
    }
    if (!reduced) {
      if (granularity >= actions.size()) {
        break;
      }
      granularity = granularity * 2 < actions.size() ? granularity * 2 : actions.size();
    }
  }
  return actions;
}

int run(const std::vector<Action>& actions, bool gc, bool verbose, bool converge = false) {
  std::size_t peers = peer_count(actions);
  std::vector<Doc> docs;
  for (std::size_t peer = 0; peer < peers; ++peer) {
    docs.emplace_back(900 + peer, gc);
  }
  for (std::size_t step = 0; step < actions.size(); ++step) {
    const Action& action = actions[step];
    if (!docs[action.peer].apply_update(action.update).has_value()) {
      std::printf("step %zu: peer %zu rejected update %s\n", step, action.peer,
                  action.update_hex.c_str());
      return 1;
    }
    for (std::size_t peer = 0; peer < peers; ++peer) {
      const std::string got = docs[peer].text("root").to_string();
      if (got != action.expect[peer]) {
        std::printf("step %zu: peer %zu applied %s\n", step, action.peer,
                    action.update_hex.c_str());
        std::printf("  peer %zu text differs\n    yjs:  \"%s\"\n    ycpp: \"%s\"\n", peer,
                    escape(action.expect[peer]).c_str(), escape(got).c_str());
        std::printf("  updates up to here:\n");
        for (std::size_t index = 0; index <= step; ++index) {
          std::printf("    [%zu, \"%s\"],\n", actions[index].peer,
                      actions[index].update_hex.c_str());
        }
        return 1;
      }
      if (verbose) {
        std::printf("  ok peer %zu \"%s\"\n", peer, escape(got).c_str());
      }
    }
  }
  std::printf("no divergence in %zu updates (%zu peers, gc %s)\n", actions.size(), peers,
              gc ? "on" : "off");
  if (converge) {
    exchange(docs);
    for (std::size_t peer = 0; peer < docs.size(); ++peer) {
      const std::string text = docs[peer].text("root").to_string();
      std::printf("after exchange peer %zu text %s\n", peer, to_hex(std::span<const byte>(
                                                            reinterpret_cast<const byte*>(text.data()),
                                                            text.size()))
                                                          .c_str());
    }
    std::printf("after exchange state %s\n", to_hex(docs[0].encode_state_as_update()).c_str());
  }
  return 0;
}

void exchange(std::vector<Doc>& docs) {
  std::vector<std::vector<byte>> states;
  for (Doc& doc : docs) {
    states.push_back(doc.encode_state_as_update());
  }
  for (Doc& doc : docs) {
    for (const std::vector<byte>& state : states) {
      (void)doc.apply_update(state);
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: text_shrink <trace.json> [--all]\n");
    return 2;
  }
  const bool verbose = argc > 2 && std::string_view(argv[2]) == "--all";
  const bool converge = argc > 2 && std::string_view(argv[2]) == "--converge";
  const std::string text = read_file(argv[1]);
  const auto parsed = parse_json(text);
  if (!parsed.has_value()) {
    std::fprintf(stderr, "invalid json\n");
    return 2;
  }
  if (argc > 3 && std::string_view(argv[2]) == "--shrink") {
    const bool gc = field(*parsed, "gc").as_bool();
    std::vector<Action> actions = load_session(*parsed);
    std::printf("start: %zu updates, diverges: %s\n", actions.size(),
                settled_diverges(actions, gc) ? "yes" : "no");
    if (!settled_diverges(actions, gc)) {
      return 1;
    }
    actions = shrink(std::move(actions), gc);
    std::printf("shrunk to %zu updates:\n", actions.size());
    for (const Action& action : actions) {
      std::printf("  [%zu, \"%s\"],\n", action.peer, action.update_hex.c_str());
    }
    std::FILE* file = std::fopen(argv[3], "wb");
    if (file != nullptr) {
      std::string json = "{\"gc\":";
      json += gc ? "true" : "false";
      json += ",\"actions\":[";
      for (std::size_t index = 0; index < actions.size(); ++index) {
        json += index == 0 ? "" : ",";
        json += "{\"peer\":" + std::to_string(actions[index].peer) + ",\"update\":\"" +
                actions[index].update_hex + "\",\"expect\":[";
        for (std::size_t peer = 0; peer < peer_count(actions); ++peer) {
          json += peer == 0 ? "\"\"" : ",\"\"";
        }
        json += "]}";
      }
      json += "]}";
      std::fwrite(json.data(), 1, json.size(), file);
      std::fclose(file);
    }
    return 0;
  }

  if (parsed->kind() == AnyKind::array) {
    if (argc > 2 && std::string_view(argv[2]) == "--settle") {
      std::size_t diverged = 0;
      for (const Any& session : parsed->as_array().items) {
        const std::size_t seed = static_cast<std::size_t>(field(session, "seed").as_integer());
        const bool gc = field(session, "gc").as_bool();
        const std::vector<Action> actions = load_session(session);
        std::printf("checking seed %zu\n", seed);
        std::fflush(stdout);
        const bool bad = settled_diverges(actions, gc);
        if (bad) {
          ++diverged;
          std::printf("seed %zu (gc %s, %zu updates) diverges after exchange\n", seed,
                      gc ? "on" : "off", actions.size());
        }
      }
      std::printf("%zu of %zu sessions diverge after one exchange\n", diverged,
                  parsed->as_array().items.size());
      return diverged == 0 ? 0 : 1;
    }
    std::size_t diverged = 0;
    for (const Any& session : parsed->as_array().items) {
      const std::size_t seed = static_cast<std::size_t>(field(session, "seed").as_integer());
      const bool gc = field(session, "gc").as_bool();
      const std::vector<Action> actions = load_session(session);
      std::printf("session %zu (gc %s, %zu updates)\n", seed, gc ? "on" : "off", actions.size());
      if (run(actions, gc, verbose, converge) != 0) {
        ++diverged;
        if (!verbose) {
          std::printf("stopping at the first diverging session\n");
          return 1;
        }
      }
    }
    std::printf("%zu of %zu sessions diverge\n", diverged, parsed->as_array().items.size());
    return diverged == 0 ? 0 : 1;
  }
  const bool gc = field(*parsed, "gc").as_bool();
  return run(load_session(*parsed), gc, verbose, converge);
}
