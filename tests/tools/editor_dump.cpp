// Prints editor analysis (semantic tokens, signatures, completion candidates)
// for a script of requests, so two builds can be compared with diff.
//
// Usage: editor_dump SCRIPT [compiler flags...]
// Script lines (use \n for a newline inside CODE):
//   exec CODE        run CODE in the session
//   prepare          prepare the startup-header cache, as the REPL does before its first prompt
//   add PATH         %add a source file
//   write PATH TEXT  overwrite a file (TEXT may contain \n)
//   tokens CODE      print the semantic tokens of CODE
//   diag CODE        print the errors the editor would underline in CODE
//   sig CODE         print the signature items for CODE
//   complete CODE    print the completion items for CODE
//   # ...            comment
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <tuple>
#include <vector>

#include "cpp_interpreter.hpp"

namespace {

std::string unescape(const std::string& text) {
  std::string out;
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\\' && i + 1 < text.size() && text[i + 1] == 'n') {
      out.push_back('\n');
      ++i;
    } else {
      out.push_back(text[i]);
    }
  }
  return out;
}

std::string escape(const std::string& text) {
  std::string out;
  for (const char c : text) {
    if (c == '\n') {
      out += "\\n";
    } else {
      out.push_back(c);
    }
  }
  return out;
}

void print_tokens(const std::string& code, std::vector<example::SemanticToken> tokens) {
  std::sort(tokens.begin(), tokens.end(), [](const auto& a, const auto& b) {
    return std::make_tuple(a.begin, a.end, static_cast<int>(a.kind)) <
           std::make_tuple(b.begin, b.end, static_cast<int>(b.kind));
  });
  std::cout << "TOKENS " << escape(code) << '\n';
  for (const auto& token : tokens) {
    std::cout << "  " << token.begin << '-' << token.end << ' '
              << example::semantic_kind_name(token.kind) << ' '
              << escape(code.substr(token.begin, token.end - token.begin)) << '\n';
  }
}

void print_items(const char* tag, const std::string& code,
                 const example::CppInterpreter::Completions& result, bool items) {
  std::cout << tag << ' ' << escape(code) << "\n  prefix=" << escape(result.prefix)
            << " active_parameter=" << result.active_parameter << '\n';
  std::vector<std::string> lines;
  if (items) {
    for (const auto& item : result.items) {
      lines.push_back("item " + item.text + " | " + item.label + " | " + item.detail + " | " +
                      example::semantic_kind_name(item.kind) + " | call=" +
                      (item.insert_call ? "1" : "0") + " | prio=" + std::to_string(item.priority));
    }
    for (const auto& name : result.names) {
      lines.push_back("name " + name);
    }
  }
  for (const auto& signature : result.signatures) {
    lines.push_back("signature " + signature);
  }
  for (const auto& item : result.signature_items) {
    lines.push_back("signature_item " + item.identity + " | " + item.label + " | " + item.detail);
  }
  std::sort(lines.begin(), lines.end());
  for (const auto& line : lines) {
    std::cout << "  " << line << '\n';
  }
}

}  // namespace

// With EDITOR_DUMP_TIMING set, the time of every request goes to stderr.
struct Timer {
  const char* verb;
  std::string code;
  std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
  ~Timer() {
    if (std::getenv("EDITOR_DUMP_TIMING")) {
      const auto ms = std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - start).count();
      std::cerr << "TIME " << verb << ' ' << ms << " ms " << escape(code).substr(0, 60) << '\n';
    }
  }
};

int main(int argc, char** argv) {
  if (argc < 2) {
    std::cerr << "usage: editor_dump SCRIPT [compiler flags...]\n";
    return 2;
  }
  std::vector<std::string> flags(argv + 2, argv + argc);
  std::string error;
  auto cpp = example::CppInterpreter::create(flags, error);
  if (!cpp) {
    std::cerr << "cannot create the interpreter: " << error << '\n';
    return 1;
  }
  std::ifstream script(argv[1]);
  std::string line;
  while (std::getline(script, line)) {
    if (line.empty() || line[0] == '#') {
      continue;
    }
    const auto space = line.find(' ');
    const std::string verb = line.substr(0, space);
    const std::string rest = space == std::string::npos ? std::string() : line.substr(space + 1);
    if (verb == "exec") {
      Timer timer{"exec", rest};
      std::cout << "EXEC " << (cpp->execute(unescape(rest)) ? "ok" : "failed") << '\n';
    } else if (verb == "prepare") {
      Timer timer{"prepare", ""};
      cpp->prepare_editor();
      std::cout << "PREPARE pch=" << (cpp->editor_pch_path().empty() ? "no" : "yes") << '\n';
    } else if (verb == "add") {
      const auto result = cpp->add_source(rest);
      std::cout << "ADD " << (result.ok ? "ok" : "failed: " + result.message) << '\n';
    } else if (verb == "write") {
      const auto split = rest.find(' ');
      std::ofstream(rest.substr(0, split), std::ios::trunc) << unescape(rest.substr(split + 1));
    } else if (verb == "tokens") {
      const auto code = unescape(rest);
      Timer timer{"tokens", code};
      print_tokens(code, cpp->semantic_tokens(code));
    } else if (verb == "diag") {
      const auto code = unescape(rest);
      Timer timer{"diag", code};
      const auto analysis = cpp->semantic_analysis(code);
      std::cout << "DIAG " << escape(code) << '\n';
      for (const auto& error : analysis.diagnostics) {
        std::cout << "  " << error.begin << '-' << error.end << ' '
                  << escape(code.substr(error.begin, error.end - error.begin)) << " : "
                  << escape(error.message) << '\n';
      }
    } else if (verb == "sig") {
      const auto code = unescape(rest);
      Timer timer{"sig", code};
      print_items("SIG", code, cpp->signatures(code), false);
    } else if (verb == "complete") {
      const auto code = unescape(rest);
      Timer timer{"complete", code};
      print_items("COMPLETE", code, cpp->complete(code), true);
    } else {
      std::cerr << "unknown directive: " << verb << '\n';
      return 2;
    }
  }
  return 0;
}
