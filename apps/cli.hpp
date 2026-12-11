// Small helpers shared by the programs in apps/: command-line options and JSON output.
#pragma once

#include <cstdint>
#include <cstdio>
#include <iostream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

#include "mdfeed/stats.hpp"

namespace mdfeed::cli {

// Parses "--name value" pairs and bare "--flag" switches.
class Args {
 public:
  Args(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
      std::string key = argv[i];
      if (key.rfind("--", 0) != 0) {
        throw std::invalid_argument("unexpected argument: " + key);
      }
      key = key.substr(2);
      if (i + 1 < argc && std::string(argv[i + 1]).rfind("--", 0) != 0) {
        values_[key] = argv[++i];
      } else {
        values_[key] = "";  // a switch
      }
    }
  }

  [[nodiscard]] bool has(const std::string& key) const { return values_.count(key) != 0; }

  [[nodiscard]] std::string str(const std::string& key, const std::string& fallback = "") const {
    const auto it = values_.find(key);
    return it == values_.end() ? fallback : it->second;
  }

  [[nodiscard]] std::string required(const std::string& key) const {
    if (!has(key) || str(key).empty()) {
      throw std::invalid_argument("missing --" + key);
    }
    return str(key);
  }

  [[nodiscard]] double num(const std::string& key, double fallback) const {
    return has(key) ? std::stod(str(key)) : fallback;
  }

  [[nodiscard]] std::uint64_t u64(const std::string& key, std::uint64_t fallback) const {
    return has(key) ? std::stoull(str(key)) : fallback;
  }

 private:
  std::map<std::string, std::string> values_;
};

// Builds a JSON object in insertion order: Json().add("a", 1).add("b", "x").str()
class Json {
 public:
  Json& add(const std::string& key, const std::string& value) {
    return raw(key, "\"" + escape(value) + "\"");
  }
  Json& add(const std::string& key, const char* value) { return add(key, std::string(value)); }
  Json& add(const std::string& key, bool value) { return raw(key, value ? "true" : "false"); }
  Json& add(const std::string& key, double value) { return raw(key, number(value)); }
  Json& add(const std::string& key, const std::vector<double>& values) {  // a JSON array
    std::string out = "[";
    for (std::size_t i = 0; i < values.size(); ++i) {
      out += (i == 0 ? "" : ", ") + number(values[i]);
    }
    return raw(key, out + "]");
  }
  template <class T>
    requires std::is_integral_v<T>
  Json& add(const std::string& key, T value) {
    return raw(key, std::to_string(value));
  }
  Json& add(const std::string& key, const Json& object) { return raw(key, object.str()); }
  Json& add(const std::string& key, const LatencySummary& s) {
    return add(key, Json()
                        .add("count", s.count)
                        .add("mean", s.mean)
                        .add("min", s.min)
                        .add("p50", s.p50)
                        .add("p90", s.p90)
                        .add("p99", s.p99)
                        .add("p99_9", s.p999)
                        .add("max", s.max));
  }

  [[nodiscard]] std::string str() const {
    std::string out = "{";
    for (std::size_t i = 0; i < fields_.size(); ++i) {
      out += (i == 0 ? "" : ", ") + fields_[i];
    }
    return out + "}";
  }

 private:
  Json& raw(const std::string& key, const std::string& value) {
    fields_.push_back("\"" + escape(key) + "\": " + value);
    return *this;
  }
  static std::string number(double value) {
    std::ostringstream out;
    out.precision(10);
    out << value;
    return out.str();
  }
  static std::string escape(const std::string& s) {
    std::string out;
    for (const char c : s) {
      if (c == '"' || c == '\\') out += '\\';
      out += c;
    }
    return out;
  }
  std::vector<std::string> fields_;
};

// Prints the summary and, if --json PATH was given, writes it there too.
inline void emit(const Args& args, const Json& json) {
  std::cout << json.str() << std::endl;
  if (args.has("json")) {
    FILE* f = std::fopen(args.str("json").c_str(), "w");
    if (f == nullptr) {
      throw std::runtime_error("cannot write " + args.str("json"));
    }
    std::fprintf(f, "%s\n", json.str().c_str());
    std::fclose(f);
  }
}

}  // namespace mdfeed::cli
