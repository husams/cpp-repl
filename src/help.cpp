#include "help.hpp"

#include <algorithm>
#include <ostream>
#include <utility>

#include "commands.hpp"
#include "repl_options.hpp"

namespace example {
namespace {

constexpr std::size_t kWidth = 80;
constexpr const char* kOtherGroup = "Other";

// Group and example for a command; the table supplies everything else.
struct HelpEntry {
  const char* name;
  const char* group;
  const char* example;
};

constexpr const char* kLibraries = "Libraries";
constexpr const char* kSources = "Sources and compile options";
constexpr const char* kInspection = "Inspection";
constexpr const char* kDefinitions = "Definitions for missing symbols";
constexpr const char* kHooks = "Mocks and hooks";
constexpr const char* kSession = "Session";

// Group order of the overview follows the order of first appearance here.
const HelpEntry kEntries[] = {
    {"%lib", kLibraries, "%lib libz.so"},
    {"%libs", kLibraries, "%libs z"},
    {"%libinfo", kLibraries, "%libinfo libz.so"},
    {"%paths", kLibraries, "%paths"},
    {"%add-path", kLibraries, "%add-path /opt/lib:/usr/local/lib"},
    {"%add", kSources, "%add src/util.cpp"},
    {"%source", kSources, "%source setup.repl"},
    {"%reload", kSources, "%reload src/util.cpp"},
    {"%compile-opts", kSources, "%compile-opts src/util.cpp"},
    {"%add-compile-opt", kSources, "%add-compile-opt -DDEBUG=1"},
    {"%set-compile-opts", kSources, "%set-compile-opts -std=c++20 -Iinclude"},
    {"%use-compile-opts", kSources, "%use-compile-opts src/util.cpp"},
    {"%class", kInspection, "%class Widget"},
    {"%methods", kInspection, "%methods Widget access public"},
    {"%fields", kInspection, "%fields Widget include-parents true"},
    {"%info", kInspection, "%info Widget::draw"},
    {"%syminfo", kInspection, "%syminfo Widget::draw"},
    {"%type", kInspection, "%type Widget::draw"},
    {"%asm", kInspection, "%asm add"},
    {"%ir", kInspection, "%ir add"},
    {"%ast", kInspection, "%ast Widget::draw"},
    {"%demangle", kInspection, "%demangle _ZN6Widget4drawEv"},
    {"%symbols", kInspection, "%symbols lib libz name crc"},
    {"%vars", kInspection, "%vars"},
    {"%define", kDefinitions, "%define counter cpp`0`"},
    {"%generate-defines", kDefinitions, "%generate-defines api.hpp --output defs.repl"},
    {"%prepare-defines", kDefinitions, "%prepare-defines api.hpp"},
    {"%commit-defines", kDefinitions, "%commit-defines"},
    {"%cancel-defines", kDefinitions, "%cancel-defines"},
    {"%mock", kHooks, "%mock int add(int a, int b) cpp`return a * b;`"},
    {"%pre", kHooks, "%pre int add(int a, int b) cpp`printf(\"add\\n\");`"},
    {"%post", kHooks, "%post int add(int a, int b) cpp`printf(\"%d\\n\", result);`"},
    {"%restore", kHooks, "%restore int add(int a, int b)"},
    {"%hooks", kHooks, "%hooks"},
    {"%set", kSession, "%set print_values = false"},
    {"%time", kSession, "%time fib(30)"},
    {"%edit", kSession, "%edit scratch.cpp"},
    {"%history", kSession, "%history 5"},
    {"%save", kSession, "%save session.repl"},
    {"%restore-session", kSession, "%restore-session"},
    {"%undo", kSession, "%undo 2"},
    {"%reset", kSession, "%reset"},
    {"%try", kSession, "%try risky_call(0)"},
    {"!", kSession, "!ls -l"},
    {"%clear", kSession, "%clear"},
    {"%help", kSession, "%help symbols"},
    {"%quit", kSession, "%quit"},
};

const HelpEntry* find_entry(std::string_view name) {
  for (const HelpEntry& entry : kEntries) {
    if (name == entry.name) return &entry;
  }
  return nullptr;
}

const char* group_of(const CommandInfo& command) {
  const HelpEntry* entry = find_entry(command.name);
  return entry != nullptr ? entry->group : kOtherGroup;
}

std::vector<const char*> group_order() {
  std::vector<const char*> order;
  for (const HelpEntry& entry : kEntries) {
    if (std::find(order.begin(), order.end(), entry.group) == order.end())
      order.push_back(entry.group);
  }
  order.push_back(kOtherGroup);
  return order;
}

// Optimal string alignment distance: insert, delete, substitute and swap two
// adjacent characters each cost one.
std::size_t edit_distance(std::string_view a, std::string_view b) {
  std::vector<std::vector<std::size_t>> d(a.size() + 1, std::vector<std::size_t>(b.size() + 1));
  for (std::size_t i = 0; i <= a.size(); ++i) d[i][0] = i;
  for (std::size_t j = 0; j <= b.size(); ++j) d[0][j] = j;
  for (std::size_t i = 1; i <= a.size(); ++i) {
    for (std::size_t j = 1; j <= b.size(); ++j) {
      const std::size_t cost = a[i - 1] == b[j - 1] ? 0 : 1;
      d[i][j] = std::min({d[i - 1][j] + 1, d[i][j - 1] + 1, d[i - 1][j - 1] + cost});
      if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1])
        d[i][j] = std::min(d[i][j], d[i - 2][j - 2] + 1);
    }
  }
  return d[a.size()][b.size()];
}

std::string_view without_percent(std::string_view name) {
  if (!name.empty() && name.front() == '%') name.remove_prefix(1);
  return name;
}

void write_notes(std::ostream& out) {
  static const char* const kNotes[] = {
      "Other input is C++; expression values print by default. "
      "%set print_values = false disables automatic output.",
      "Incomplete C++ continues on the next line, including blank lines; Ctrl+C cancels it.",
      "Hooks accept multiline cpp`...` blocks; an empty body clears a hook. Order: pre, "
      "mock/original, post; arguments are named in the signature, methods use self/this, "
      "post uses result.",
      "Most command arguments accept multiline ``shell script`` blocks; stdout replaces "
      "each block before the command runs. %set and $option never run shell substitutions.",
      "Keys: Tab complete, Ctrl+J newline, Ctrl+L clear screen, Ctrl+C cancel, Ctrl+D exit. "
      "Overload menu: Up/Down select, Tab accept, Escape close.",
  };
  out << "\nNotes\n";
  for (const char* note : kNotes) {
    for (const std::string& line : wrap_text(note, kWidth - 2)) out << "  " << line << '\n';
  }
}

}  // namespace

std::vector<std::string> wrap_text(std::string_view text, std::size_t width, std::size_t indent) {
  std::vector<std::string> lines;
  std::string current;
  std::size_t position = 0;
  while (position < text.size()) {
    const std::size_t end = std::min(text.find(' ', position), text.size());
    const std::string_view word = text.substr(position, end - position);
    position = end + 1;
    if (word.empty()) continue;
    bool has_text = current.find_first_not_of(' ') != std::string::npos;
    if (has_text && current.size() + 1 + word.size() > width) {
      lines.push_back(std::move(current));
      current.assign(indent, ' ');
      has_text = false;
    }
    if (has_text) current += ' ';
    current += word;
  }
  if (!current.empty()) lines.push_back(std::move(current));
  return lines;
}

std::string suggest_name(std::string_view typed, const std::vector<std::string>& candidates) {
  if (typed.empty()) return "";
  const std::size_t allowed = typed.size() >= 4 ? 2 : 1;
  std::string best;
  std::size_t best_distance = allowed + 1;
  std::string only_prefix;
  std::size_t prefix_matches = 0;
  for (const std::string& candidate : candidates) {
    if (candidate == typed) return "";
    const std::size_t distance = edit_distance(typed, candidate);
    if (distance < best_distance) {
      best_distance = distance;
      best = candidate;
    }
    if (typed.size() >= 2 && candidate.compare(0, typed.size(), typed) == 0) {
      only_prefix = candidate;
      ++prefix_matches;
    }
  }
  if (!best.empty()) return best;
  return prefix_matches == 1 ? only_prefix : "";
}

std::string suggest_command(std::string_view typed) {
  const std::string_view bare = without_percent(typed);
  // The usual wrong guess for the way out.
  if (bare == "exit" || bare == "q" || bare == "bye") return "%quit";
  std::vector<std::string> names;
  for (const CommandInfo& command : command_table()) {
    const std::string_view name = without_percent(command.name);
    if (name != "!") names.emplace_back(name);
  }
  const std::string suggestion = suggest_name(bare, names);
  return suggestion.empty() ? "" : "%" + suggestion;
}

std::string unknown_command_message(std::string_view name) {
  const std::string suggestion = suggest_command(name);
  return "unknown command '" + std::string(name) + "'" +
         (suggestion.empty() ? " (try %help)" : " (did you mean '" + suggestion + "'? try %help)");
}

std::string unknown_option_message(std::string_view name) {
  std::vector<std::string> names;
  for (const std::string_view option : repl_option_names) names.emplace_back(option);
  const std::string suggestion = suggest_name(name, names);
  return "unknown option '" + std::string(name) + "'" +
         (suggestion.empty() ? "" : " (did you mean '" + suggestion + "'?)");
}

bool write_help(std::ostream& out, std::string_view topic) {
  if (topic.empty()) {
    std::size_t name_width = 0;
    for (const CommandInfo& command : command_table())
      name_width = std::max(name_width, std::string(command.name).size());
    name_width = std::min<std::size_t>(name_width, 22);
    const std::size_t column = 2 + name_width + 2;
    out << "Commands: %help <command> shows the grammar and an example\n";
    for (const char* group : group_order()) {
      bool first = true;
      for (const CommandInfo& command : command_table()) {
        if (std::string_view(group_of(command)) != group) continue;
        if (first) out << '\n' << group << '\n';
        first = false;
        const std::vector<std::string> lines =
            wrap_text(command.description, kWidth - column, 0);
        out << "  " << command.name;
        const std::size_t used = 2 + std::string(command.name).size();
        out << std::string(used < column ? column - used : 1, ' ');
        for (std::size_t i = 0; i < lines.size(); ++i) {
          if (i != 0) out << std::string(column, ' ');
          out << lines[i] << '\n';
        }
      }
    }
    write_notes(out);
    return true;
  }

  const std::string_view bare = without_percent(topic);
  const CommandInfo* command = nullptr;
  for (const CommandInfo& candidate : command_table()) {
    if (without_percent(candidate.name) == bare) {
      command = &candidate;
      break;
    }
  }
  if (command == nullptr) {
    const std::string suggestion = suggest_command(topic);
    out << "error: no help for '" << topic << "'"
        << (suggestion.empty() ? " (try %help)" : " (did you mean '" + suggestion + "'?)") << '\n';
    return false;
  }
  for (const std::string& line :
       wrap_text("usage: " + std::string(command->name) + command->usage, kWidth, 4))
    out << line << '\n';
  for (const std::string& line : wrap_text(command->description, kWidth - 2, 0))
    out << "  " << line << '\n';
  if (command->kind == CommandKind::Set) {
    std::string options;
    for (const std::string_view option : repl_option_names)
      options += (options.empty() ? "" : ", ") + std::string(option);
    for (const std::string& line :
         wrap_text("options: " + options + " (query one with $<option>)", kWidth - 2, 2))
      out << "  " << line << '\n';
  }
  if (const HelpEntry* entry = find_entry(command->name))
    out << "example:\n  " << entry->example << '\n';
  return true;
}

}  // namespace example
