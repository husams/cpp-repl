#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include <gtest/gtest.h>

#include "cpp_interpreter.hpp"
#include "editor_diagnostic.hpp"

namespace example {
namespace {

using namespace std::chrono_literals;

bool has(const std::vector<std::string>& names, const std::string& name) {
  return std::find(names.begin(), names.end(), name) != names.end();
}

bool has_signature(const CppInterpreter::Completions& result, const std::string& fragment) {
  return std::any_of(result.signature_items.begin(), result.signature_items.end(),
                     [&](const auto& item) {
                       return item.label.find(fragment) != std::string::npos;
                     });
}

struct ScratchTree {
  std::filesystem::path root = std::filesystem::temp_directory_path() /
                               ("cpp-repl-editor-worker-" + std::to_string(getpid()));

  ScratchTree() { std::filesystem::create_directories(root); }
  ~ScratchTree() { std::filesystem::remove_all(root); }
  void write(const std::string& name, const std::string& text) const {
    std::ofstream(root / name, std::ios::trunc) << text;
  }
};

std::unique_ptr<CppInterpreter> make(const std::vector<std::string>& args = {}) {
  std::string error;
  auto cpp = CppInterpreter::create(args, error);
  EXPECT_NE(cpp, nullptr) << error;
  return cpp;
}

std::string spelled(const std::string& text, const EditorDiagnostic& diagnostic) {
  return text.substr(diagnostic.begin, diagnostic.end - diagnostic.begin);
}

// ---- Diagnostics while typing ------------------------------------------------

TEST(EditorDiagnosticsTest, UndeclaredNameInFinishedCodeIsTheFirstError) {
  auto cpp = make();
  ASSERT_NE(cpp, nullptr);
  const std::string text = "int x = 1; int y = missing_name + 1;";
  const auto analysis = cpp->semantic_analysis(text);
  ASSERT_FALSE(analysis.diagnostics.empty());
  EXPECT_EQ(spelled(text, analysis.diagnostics.front()), "missing_name");
  EXPECT_NE(analysis.diagnostics.front().message.find("missing_name"), std::string::npos)
      << analysis.diagnostics.front().message;
}

TEST(EditorDiagnosticsTest, OnlyTheFirstErrorIsReported) {
  auto cpp = make();
  ASSERT_NE(cpp, nullptr);
  const std::string text = "int a = first_missing; int b = second_missing; int c = 0;";
  const auto analysis = cpp->semantic_analysis(text);
  ASSERT_FALSE(analysis.diagnostics.empty());
  EXPECT_EQ(spelled(text, analysis.diagnostics.front()), "first_missing");
}

TEST(EditorDiagnosticsTest, UnfinishedInputIsNotFlagged) {
  auto cpp = make();
  ASSERT_NE(cpp, nullptr);
  ASSERT_TRUE(cpp->execute("#include <vector>"));
  ASSERT_TRUE(cpp->execute("int known(int); int value = 3;"));
  const std::vector<std::string> unfinished = {
      "int x = known(",           // open bracket
      "int x = known(1, ",        // open bracket after a comma
      "int x = (1 + ",            // missing operand
      "int x = value +",          // trailing operator
      "int x = va",               // half-typed name
      "int x = known(value, kn",  // half-typed name inside a call
      "std::vec",                 // half-typed qualified name
      "std::vector<int",          // open template argument list
      "for (int i = 0; i < 3;",   // open statement
      "if (value) {\n  value = 2;",  // open block
      "int x = \"abc",            // open string
      "struct S { int a;",        // open class
      "int x = known",            // finished name, but still the last token
  };
  for (const auto& text : unfinished) {
    const auto analysis = cpp->semantic_analysis(text);
    EXPECT_TRUE(analysis.diagnostics.empty())
        << "flagged unfinished input '" << text << "': "
        << (!analysis.diagnostics.empty() ? analysis.diagnostics.front().message : std::string());
  }
}

TEST(EditorDiagnosticsTest, ErrorBecomesVisibleOnceTheTokenIsFollowedByMoreText) {
  auto cpp = make();
  ASSERT_NE(cpp, nullptr);
  EXPECT_TRUE(cpp->semantic_analysis("int x = unknown_thing").diagnostics.empty());
  const std::string finished = "int x = unknown_thing;";
  const auto analysis = cpp->semantic_analysis(finished);
  ASSERT_FALSE(analysis.diagnostics.empty());
  EXPECT_EQ(spelled(finished, analysis.diagnostics.front()), "unknown_thing");
}

TEST(EditorDiagnosticsTest, ValidInputIsNeverFlagged) {
  auto cpp = make();
  ASSERT_NE(cpp, nullptr);
  ASSERT_TRUE(cpp->execute("#include <vector>"));
  ASSERT_TRUE(cpp->execute("#include <string>"));
  ASSERT_TRUE(cpp->execute("#include <map>"));
  ASSERT_TRUE(cpp->execute("#include <algorithm>"));
  ASSERT_TRUE(cpp->execute("#include <iostream>"));
  ASSERT_TRUE(cpp->execute("#define SQUARE(x) ((x) * (x))"));
  ASSERT_TRUE(cpp->execute("namespace geo { struct Point { int x; int y; }; "
                           "int dist(Point, Point); int dist(Point, int); "
                           "inline namespace v2 { int scale(int); } }"));
  ASSERT_TRUE(cpp->execute("template <typename T> T clamp_to(T v, T lo, T hi) "
                           "{ return v < lo ? lo : (v > hi ? hi : v); }"));
  ASSERT_TRUE(cpp->execute("int twice(int x) { return 2 * x; }"));
  const std::vector<std::string> valid = {
      "int a = twice(4) + SQUARE(3);",
      "geo::Point p{1, 2}; int d = geo::dist(p, p) + geo::scale(2);",
      "std::vector<int> v{3, 1, 2}; std::sort(v.begin(), v.end());",
      "std::map<std::string, int> m; m[\"a\"] = clamp_to(5, 1, 3);",
      "auto f = [](int x) { return x * 2; }; int r = f(3);",
      "for (auto& e : std::vector<int>{1, 2}) { e += 1; }",
      "std::cout << \"hello \" << twice(2) << std::endl;",
      "std::string s = std::string(\"a\") + \"b\"; s.size();",
      "struct Local { int q = 0; int get() const { return q; } }; Local l; l.get();",
      "std::vector<std::pair<int, std::string>> pairs; pairs.emplace_back(1, \"x\");",
      "template <typename T> struct Box { T value; }; Box<int> bx{1};",
      "enum class Mode { Fast, Slow }; Mode mode = Mode::Fast;",
      "int* raw = new int[4]; delete[] raw;",
      "static_assert(sizeof(int) >= 4, \"int\");",
      // The REPL lets a later input replace a definition; the analysis sees both.
      "int twice(int x) { return x + x; }",
      "struct Local { int different = 0; };",
      "int a = 1; int a = 2;",
  };
  for (const auto& text : valid) {
    const auto analysis = cpp->semantic_analysis(text);
    EXPECT_TRUE(analysis.diagnostics.empty())
        << "flagged valid input '" << text << "': "
        << (!analysis.diagnostics.empty() ? analysis.diagnostics.front().message : std::string());
  }
}

TEST(EditorDiagnosticsTest, SessionDeclarationsAreVisibleToTheAnalysis) {
  auto cpp = make();
  ASSERT_NE(cpp, nullptr);
  const std::string text = "int y = defined_later(1);";
  EXPECT_FALSE(cpp->semantic_analysis(text).diagnostics.empty());
  ASSERT_TRUE(cpp->execute("int defined_later(int v) { return v; }"));
  EXPECT_TRUE(cpp->semantic_analysis(text).diagnostics.empty());
}

// ---- Keeping the error where it belongs while the text changes ---------------

TEST(EditorDiagnosticTrackerTest, FollowsEditsThatDoNotTouchTheError) {
  const std::string before = "int a = 1; int b = bad_name;";
  set_editor_cursor(before.size());
  note_editor_diagnostics(before, {{19, 27, "use of undeclared identifier"}});
  EXPECT_EQ(editor_diagnostic_for(before)->begin, 19u);

  // Text typed after the error leaves it alone.
  set_editor_cursor(before.size() + 11);
  const auto after = editor_diagnostic_for(before + " int c = 0;");
  ASSERT_TRUE(after.has_value());
  EXPECT_EQ(after->begin, 19u);
  EXPECT_EQ(after->end, 27u);

  // Text typed before it moves it.
  set_editor_cursor(0);
  const auto moved = editor_diagnostic_for("int z; " + before);
  ASSERT_TRUE(moved.has_value());
  EXPECT_EQ(moved->begin, 26u);
  EXPECT_EQ(moved->end, 34u);
}

TEST(EditorDiagnosticTrackerTest, DropsTheErrorWhenTheEditTouchesIt) {
  const std::string before = "int b = bad_name;";
  set_editor_cursor(0);
  note_editor_diagnostics(before, {{8, 16, "use of undeclared identifier"}});
  EXPECT_FALSE(editor_diagnostic_for("int b = bad_nam;").has_value());
  note_editor_diagnostics(before, {{8, 16, "x"}});
  EXPECT_FALSE(editor_diagnostic_for("int b = bad_namee;").has_value());
  note_editor_diagnostics(before, {{8, 16, "x"}});
  EXPECT_FALSE(editor_diagnostic_for("int b = xbad_name;").has_value());
  note_editor_diagnostics(before, {{8, 16, "x"}});
  EXPECT_FALSE(editor_diagnostic_for("").has_value());
}

TEST(EditorDiagnosticTrackerTest, ANewAnalysisReplacesTheOldOne) {
  set_editor_cursor(0);
  note_editor_diagnostics("int b = bad_name;", {{8, 16, "old"}});
  note_editor_diagnostics("int b = bad_name;", {});
  EXPECT_FALSE(editor_diagnostic_for("int b = bad_name;").has_value());
}

TEST(EditorDiagnosticTrackerTest, TheFirstErrorThatIsNotBeingTypedWins) {
  const std::string text = "int a = first_bad; int b = second_bad;";
  note_editor_diagnostics(text, {{8, 17, "first"}, {30, 40, "second"}});
  set_editor_cursor(text.size());
  EXPECT_EQ(editor_diagnostic_for(text)->message, "first");
  // The cursor in the first name: that one is still being typed.
  set_editor_cursor(12);
  EXPECT_EQ(editor_diagnostic_for(text)->message, "second");
}

TEST(EditorDiagnosticTrackerTest, ACallWhoseArgumentsAreBeingTypedIsNotFlagged) {
  // Typing "(" closes it, so the call is complete while its arguments are not.
  const std::string call = "f()";
  note_editor_diagnostics(call, {{0, 1, "no matching function for call to 'f'"}});
  set_editor_cursor(2);  // between the parentheses
  EXPECT_FALSE(editor_diagnostic_for(call).has_value());
  set_editor_cursor(3);  // after the call
  EXPECT_TRUE(editor_diagnostic_for(call).has_value());

  const std::string nested = "int x = g(1) + f(h(, 2));";
  note_editor_diagnostics(nested, {{8, 9, "in g"}, {16, 17, "in f"}, {18, 19, "in h"}});
  set_editor_cursor(19);  // inside h(...)
  const auto shown = editor_diagnostic_for(nested);
  ASSERT_TRUE(shown.has_value());
  EXPECT_EQ(shown->message, "in g") << "g's call is finished, f's and h's are not";
}

TEST(EditorDiagnosticTrackerTest, QualifiedAndMemberCallsAreRecognisedAsBeingTyped) {
  for (const std::string call : {"ns::inner::f()", "obj.method()", "ptr->method()", "Box<int>::make()"}) {
    note_editor_diagnostics(call, {{0, 3, "no matching function"}});
    set_editor_cursor(call.size() - 1);  // between the parentheses
    EXPECT_FALSE(editor_diagnostic_for(call).has_value()) << call;
    set_editor_cursor(call.size());
    EXPECT_TRUE(editor_diagnostic_for(call).has_value()) << call;
  }
}

TEST(EditorDiagnosticTrackerTest, AnEditInTheSameStatementDropsTheErrorButANewStatementKeepsIt) {
  const std::string before = "int a = bad_name; int b = 1;";
  set_editor_cursor(before.size());
  note_editor_diagnostics(before, {{8, 16, "use of undeclared identifier"}});
  EXPECT_TRUE(editor_diagnostic_for(before + " int c;").has_value());
  EXPECT_FALSE(editor_diagnostic_for("int a = bad_name + 1; int b = 1;").has_value());
  EXPECT_FALSE(editor_diagnostic_for("int a = bad_name ; int b = 1;").has_value());
}

TEST(EditorDiagnosticTrackerTest, MessageIsOneShortLine) {
  const auto text = editor_diagnostic_text(
      EditorDiagnostic{0, 1, std::string("a\nb ") + std::string(300, 'x')});
  EXPECT_EQ(text.find('\n'), std::string::npos);
  EXPECT_LT(text.size(), 140u);
  EXPECT_EQ(text.rfind("  error: ", 0), 0u);
}

// ---- The background worker ---------------------------------------------------

struct Wakeups {
  std::atomic<int> count{0};
};

template <typename Condition>
bool eventually(Condition condition, std::chrono::milliseconds limit = 20000ms) {
  const auto deadline = std::chrono::steady_clock::now() + limit;
  while (std::chrono::steady_clock::now() < deadline) {
    if (condition()) return true;
    std::this_thread::sleep_for(5ms);
  }
  return condition();
}

TEST(EditorBackgroundAnalysisTest, ResultMatchesTheSynchronousAnalysisAndWakesTheEditor) {
  auto cpp = make();
  ASSERT_NE(cpp, nullptr);
  ASSERT_TRUE(cpp->execute("int worker_target(int); double worker_target(double);"));
  const std::string text = "int w = worker_target(1) + not_declared_here;";
  Wakeups wakeups;
  cpp->set_background_notify([&] { ++wakeups.count; });
  cpp->begin_background_editing();

  EXPECT_FALSE(cpp->background_semantic_analysis(text).has_value())
      << "the first request must not wait for the analysis";
  ASSERT_TRUE(eventually([&] { return wakeups.count.load() > 0; }));
  const auto background = cpp->background_semantic_analysis(text);
  ASSERT_TRUE(background.has_value());
  cpp->end_background_editing();

  const auto direct = cpp->semantic_analysis(text);
  ASSERT_EQ(background->tokens.size(), direct.tokens.size());
  for (std::size_t i = 0; i < direct.tokens.size(); ++i) {
    EXPECT_EQ(background->tokens[i].begin, direct.tokens[i].begin);
    EXPECT_EQ(background->tokens[i].end, direct.tokens[i].end);
    EXPECT_EQ(background->tokens[i].kind, direct.tokens[i].kind);
  }
  ASSERT_FALSE(background->diagnostics.empty());
  EXPECT_EQ(spelled(text, background->diagnostics.front()), "not_declared_here");
}

TEST(EditorBackgroundAnalysisTest, SignaturesMatchTheSynchronousAnalysis) {
  auto cpp = make();
  ASSERT_NE(cpp, nullptr);
  ASSERT_TRUE(cpp->execute("int sig_target(int); double sig_target(double, int);"));
  Wakeups wakeups;
  cpp->set_background_notify([&] { ++wakeups.count; });
  cpp->begin_background_editing();
  EXPECT_FALSE(cpp->background_signatures("sig_target(").has_value());
  ASSERT_TRUE(eventually([&] { return wakeups.count.load() > 0; }));
  const auto background = cpp->background_signatures("sig_target(");
  ASSERT_TRUE(background.has_value());
  cpp->end_background_editing();
  const auto direct = cpp->signatures("sig_target(");
  ASSERT_EQ(background->signature_items.size(), direct.signature_items.size());
  EXPECT_GE(background->signature_items.size(), 2u);
  EXPECT_TRUE(has_signature(*background, "double"));
}

TEST(EditorBackgroundAnalysisTest, ResultsDoNotSurviveASessionChange) {
  auto cpp = make();
  ASSERT_NE(cpp, nullptr);
  Wakeups wakeups;
  cpp->set_background_notify([&] { ++wakeups.count; });
  const std::string text = "int later = defined_after_edit(1);";
  cpp->begin_background_editing();
  EXPECT_FALSE(cpp->background_semantic_analysis(text).has_value());
  ASSERT_TRUE(eventually([&] { return wakeups.count.load() > 0; }));
  ASSERT_FALSE(cpp->background_semantic_analysis(text)->diagnostics.empty());
  cpp->end_background_editing();

  ASSERT_TRUE(cpp->execute("int defined_after_edit(int v) { return v; }"));
  wakeups.count = 0;
  cpp->begin_background_editing();
  EXPECT_FALSE(cpp->background_semantic_analysis(text).has_value())
      << "an answer for the old session must not be reused";
  ASSERT_TRUE(eventually([&] { return wakeups.count.load() > 0; }));
  EXPECT_TRUE(cpp->background_semantic_analysis(text)->diagnostics.empty());
  cpp->end_background_editing();
}

TEST(EditorBackgroundAnalysisTest, SynchronousRequestsStopTheWorkerAndStaySafe) {
  auto cpp = make();
  ASSERT_NE(cpp, nullptr);
  ASSERT_TRUE(cpp->execute("#include <vector>"));
  ASSERT_TRUE(cpp->execute("#include <map>"));
  ASSERT_TRUE(cpp->execute("std::vector<int> shared_state{1, 2, 3};"));
  cpp->set_background_notify([] {});
  cpp->begin_background_editing();
  for (int round = 0; round < 6; ++round) {
    // Keep the worker busy, then ask for the same session from this thread.
    (void)cpp->background_semantic_analysis("std::map<int, std::vector<int>> m" +
                                            std::to_string(round) + "; shared_state.size();");
    (void)cpp->background_signatures("shared_state.push_back(");
    const auto members = cpp->complete("shared_state.pu");
    EXPECT_TRUE(has(members.names, "push_back")) << "round " << round;
    EXPECT_FALSE(cpp->signatures("shared_state.push_back(").signature_items.empty());
  }
  cpp->end_background_editing();
  // Nothing was left half-done: the session still runs input.
  EXPECT_TRUE(cpp->execute("shared_state.push_back(4);"));
  EXPECT_NE(cpp->evaluate("shared_state.size()").value_or("").find("4"), std::string::npos);
}

TEST(EditorBackgroundAnalysisTest, CancelledRequestsLeaveNoResultBehind) {
  auto cpp = make();
  ASSERT_NE(cpp, nullptr);
  ASSERT_TRUE(cpp->execute("#include <vector>"));
  Wakeups wakeups;
  cpp->set_background_notify([&] { ++wakeups.count; });
  cpp->begin_background_editing();
  const std::string stale = "std::vector<int> stale_text; int s = stale_text.size();";
  (void)cpp->background_semantic_analysis(stale);
  cpp->cancel_background_editing();  // a key arrived
  const std::string fresh = "std::vector<int> fresh_text; int f = fresh_text.size();";
  EXPECT_FALSE(cpp->background_semantic_analysis(fresh).has_value());
  ASSERT_TRUE(eventually([&] { return cpp->background_semantic_analysis(fresh).has_value(); }));
  cpp->end_background_editing();
}

TEST(EditorBackgroundAnalysisTest, DestroyingTheInterpreterWhileTheWorkerRunsIsSafe) {
  for (int round = 0; round < 3; ++round) {
    auto cpp = make();
    ASSERT_NE(cpp, nullptr);
    ASSERT_TRUE(cpp->execute("#include <vector>"));
    ASSERT_TRUE(cpp->execute("#include <string>"));
    cpp->begin_background_editing();
    (void)cpp->background_semantic_analysis("std::vector<std::string> v; v.size();");
    (void)cpp->background_signatures("std::vector<int>{}.push_back(");
  }
}

// ---- What analysis skips must not change what it shows -----------------------

TEST(EditorAnalysisCostTest, CompletionFilterStillOffersNamesThatAreVisibleSideways) {
  auto cpp = make();
  ASSERT_NE(cpp, nullptr);
  ASSERT_TRUE(cpp->execute(
      "namespace outer { enum { Alpha, Beta }; enum class Scoped { Alone }; "
      "inline namespace v1 { int Alpine; } namespace { int Alps; } int Alm; "
      "int Unrelated; struct Alder { int Alfield; }; "
      "namespace inner { int Alinner; } } "
      "using namespace outer; int Altop;"));
  const auto names = cpp->complete("outer::Al").names;
  for (const char* expected : {"Alpha", "Alps", "Alm", "Alder"}) {
    EXPECT_TRUE(has(names, expected)) << expected;
  }
  EXPECT_FALSE(has(names, "Unrelated"));
  EXPECT_FALSE(has(names, "Beta"));
  EXPECT_FALSE(has(names, "Alone"));
  EXPECT_TRUE(has(cpp->complete("Al").names, "Alpha")) << "through the using directive";
  EXPECT_TRUE(has(cpp->complete("Al").names, "Altop"));
  EXPECT_TRUE(has(cpp->complete("outer::Alder{}.Alf").names, "Alfield"));
  EXPECT_TRUE(has(cpp->complete("outer::inner::Al").names, "Alinner"));
}

TEST(EditorAnalysisCostTest, CompletionAfterAPartialEnumerationStillFindsOtherNamesByLookup) {
  auto cpp = make();
  ASSERT_NE(cpp, nullptr);
  ASSERT_TRUE(cpp->execute("namespace many { int apple; int apricot; int banana; "
                           "int cherry(int); double cherry(double); }"));
  // Typing a different name earlier in the line must still resolve it.
  EXPECT_TRUE(has(cpp->complete("int z = many::banana; many::ap").names, "apple"));
  EXPECT_TRUE(has(cpp->complete("int z = many::cherry(1); many::ba").names, "banana"));
  EXPECT_GE(cpp->signatures("many::cherry(").signature_items.size(), 2u);
}

TEST(EditorAnalysisCostTest, SignatureRequestsStillSeeOverloadsAndMembersWithoutEnumeration) {
  auto cpp = make();
  ASSERT_NE(cpp, nullptr);
  ASSERT_TRUE(cpp->execute(
      "#include <string>\n"
      "namespace sigs { int f(int); int f(double, int); struct S { int m(int); int m(char, char); }; }"));
  EXPECT_GE(cpp->signatures("sigs::f(").signature_items.size(), 2u);
  EXPECT_GE(cpp->signatures("sigs::S s; s.m(").signature_items.size(), 2u);
  EXPECT_TRUE(has_signature(cpp->signatures("std::string(\"a\").substr("), "substr"));
}

// Clang reports signature help for every call it unwinds out of, so each item
// says which opening parenthesis of the analysed text it belongs to.
TEST(EditorAnalysisCostTest, SignatureItemsNameTheParenthesisTheyDescribe) {
  auto cpp = make();
  ASSERT_NE(cpp, nullptr);
  ASSERT_TRUE(cpp->execute(
      "template <typename T, typename F> T apply(T value, F func) { return func(value); }\n"
      "int sig_add(int a, int b) { return a + b; }\n"
      "int sig_zmul(int m, int n) { return m * n; }\n"));
  const auto offsets_of = [](const CppInterpreter::Completions& result, const std::string& name) {
    std::vector<std::size_t> offsets;
    for (const auto& item : result.signature_items) {
      if (item.label.find(name) != std::string::npos) {
        EXPECT_TRUE(item.call_open.has_value()) << item.label;
        offsets.push_back(item.call_open.value_or(0));
      }
    }
    return offsets;
  };

  // A lambda parameter list is no call: only apply's own parenthesis is named.
  const std::string lambda = "apply(5, [](int x";
  const auto in_lambda = cpp->signatures(lambda);
  ASSERT_FALSE(in_lambda.signature_items.empty());
  for (const auto& item : in_lambda.signature_items) {
    ASSERT_TRUE(item.call_open.has_value()) << item.label;
    EXPECT_EQ(*item.call_open, lambda.find('(')) << item.label;
  }
  EXPECT_FALSE(offsets_of(in_lambda, "apply").empty());

  // A genuinely nested call names its own parenthesis.
  const std::string nested = "sig_add(1, sig_zmul(";
  const auto in_nested = cpp->signatures(nested);
  const auto zmul = offsets_of(in_nested, "sig_zmul");
  ASSERT_FALSE(zmul.empty());
  for (const std::size_t offset : zmul) {
    EXPECT_EQ(offset, nested.find("sig_zmul(") + std::string("sig_zmul").size());
  }
  for (const std::size_t offset : offsets_of(in_nested, "sig_add")) {
    EXPECT_EQ(offset, nested.find('('));
  }

  // The same callee at two nesting levels: the innermost parenthesis is named.
  const std::string twice = "sig_add(1, sig_add(2, ";
  const auto in_twice = cpp->signatures(twice);
  ASSERT_FALSE(in_twice.signature_items.empty());
  for (const auto& item : in_twice.signature_items) {
    EXPECT_EQ(item.call_open, std::optional<std::size_t>(twice.rfind('('))) << item.label;
  }

  // Inside a cast or a parenthesized expression Clang still reports the
  // enclosing call, whose parenthesis is the one named: not the nested one.
  for (const std::string& text : {std::string("sig_add(1, static_cast<int>("),
                                  std::string("sig_add(1, (2 + ")}) {
    const auto result = cpp->signatures(text);
    ASSERT_FALSE(result.signature_items.empty()) << text;
    for (const auto& item : result.signature_items) {
      EXPECT_TRUE(has_signature(result, "sig_add")) << text;
      EXPECT_EQ(item.call_open, std::optional<std::size_t>(text.find('('))) << text;
    }
  }
}

TEST(EditorAnalysisCostTest, AllocationFunctionsStillResolveForNewExpressions) {
  auto cpp = make();
  ASSERT_NE(cpp, nullptr);
  ASSERT_TRUE(cpp->execute(
      "#include <new>\n"
      "struct Arena { char bytes[64]; };\n"
      "void* operator new(unsigned long, Arena&) noexcept;\n"
      "void* operator new(unsigned long, Arena&, int) noexcept;\n"
      "void* operator new(unsigned long, Arena*, char) noexcept;\n"
      "inline int* use_arena(Arena& a) { return new (a) int; }\n"));
  // use_arena pulls in one overload of operator new as a dependency; the other
  // overloads must still be there for a new expression in the edited text.
  const std::string text = "Arena arena; use_arena(arena); int* p = new (arena, 1) int;";
  EXPECT_TRUE(cpp->semantic_analysis(text).diagnostics.empty());
  const std::string other = "Arena arena; use_arena(arena); int* p = new (&arena, 'c') int;";
  EXPECT_TRUE(cpp->semantic_analysis(other).diagnostics.empty());
  EXPECT_GE(cpp->signatures("Arena arena; int* q = ::operator new(1, ").signature_items.size(), 1u);
}

TEST(EditorAnalysisCostTest, PrefixHeaderDeclarationsAreStillSeenAfterSessionRedeclaration) {
  ScratchTree tree;
  tree.write("worker_header.hpp",
             "#pragma once\n"
             "struct WorkerHeaderType { int header_member; };\n"
             "int worker_header_fn(int);\n"
             "double worker_header_fn(double);\n"
             "namespace worker_ns { int in_ns(int); int in_ns(char); }\n");
  auto cpp = make({"-I" + tree.root.string()});
  ASSERT_NE(cpp, nullptr);
  ASSERT_TRUE(cpp->execute("#include \"worker_header.hpp\""));
  cpp->prepare_editor();
  ASSERT_FALSE(cpp->editor_pch_path().empty()) << cpp->editor_pch_status();

  EXPECT_GE(cpp->signatures("worker_header_fn(").signature_items.size(), 2u);
  EXPECT_GE(cpp->signatures("worker_ns::in_ns(").signature_items.size(), 2u);

  // Session code redeclares and adds to what the prefix already declared.
  ASSERT_TRUE(cpp->execute("int worker_header_fn(int v) { return v + 1; }"));
  ASSERT_TRUE(cpp->execute("long worker_header_fn(long);"));
  ASSERT_TRUE(cpp->execute("namespace worker_ns { int in_ns(double); }"));
  ASSERT_TRUE(cpp->execute("struct WorkerHeaderType; WorkerHeaderType* worker_ptr = nullptr;"));
  const auto fn = cpp->signatures("worker_header_fn(");
  EXPECT_GE(fn.signature_items.size(), 3u) << "int, double, long";
  EXPECT_TRUE(has_signature(fn, "long"));
  EXPECT_TRUE(has_signature(fn, "double"));
  const auto ns = cpp->signatures("worker_ns::in_ns(");
  EXPECT_GE(ns.signature_items.size(), 3u) << "int, char, double";
  EXPECT_TRUE(has_signature(ns, "double"));
  EXPECT_TRUE(has(cpp->complete("worker_ptr->hea").names, "header_member"));
  EXPECT_FALSE(cpp->editor_pch_path().empty()) << cpp->editor_pch_status();

  // A new definition of a function the prefix declared wins in the editor too.
  const std::string text = "int r = worker_header_fn(1);";
  const auto analysis = cpp->semantic_analysis(text);
  EXPECT_TRUE(analysis.diagnostics.empty())
      << (!analysis.diagnostics.empty() ? analysis.diagnostics.front().message : std::string());
}

TEST(EditorAnalysisCostTest, ReloadedSourceReplacesItsOldDeclarationsInTheEditor) {
  ScratchTree tree;
  tree.write("worker_header.hpp", "#pragma once\nint worker_prefix_fn(int);\n");
  tree.write("worker_source.cpp",
             "int worker_reload_fn(int v) { return v; }\n"
             "int worker_reload_old(double);\n");
  auto cpp = make({"-I" + tree.root.string()});
  ASSERT_NE(cpp, nullptr);
  ASSERT_TRUE(cpp->execute("#include \"worker_header.hpp\""));
  cpp->prepare_editor();
  ASSERT_TRUE(cpp->add_source((tree.root / "worker_source.cpp").string()).ok);
  EXPECT_TRUE(has(cpp->complete("worker_reload_o").names, "worker_reload_old"));
  EXPECT_EQ(cpp->signatures("worker_reload_fn(").signature_items.size(), 1u);

  tree.write("worker_source.cpp",
             "int worker_reload_fn(int v, int w) { return v + w; }\n"
             "int worker_reload_new(char);\n");
  ASSERT_TRUE(cpp->execute("int after_reload_marker = 1;"));
  const auto fn = cpp->signatures("worker_reload_fn(");
  ASSERT_EQ(fn.signature_items.size(), 1u);
  EXPECT_EQ(fn.signature_items.front().parameters.size(), 2u);
  EXPECT_TRUE(has(cpp->complete("worker_reload_n").names, "worker_reload_new"));
  EXPECT_FALSE(has(cpp->complete("worker_reload_o").names, "worker_reload_old"));
  EXPECT_EQ(cpp->signatures("worker_prefix_fn(").signature_items.size(), 1u);
}

} // namespace
} // namespace example
