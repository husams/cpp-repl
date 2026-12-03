# replxx-example: cpp-repl

`cpp-repl` is a C++ REPL. It uses Clang's incremental interpreter
(`clang::Interpreter`, the engine behind `clang-repl`) to compile each input on
top of the earlier ones and run it in-process with the ORC JIT. The line editor
is [replxx](https://github.com/AmokHuginnsson/replxx), with tab completion,
hints, C++ syntax highlighting, multiline editing, persistent history, custom
key bindings (Enter, Ctrl+L) and clean Ctrl+C / Ctrl+D handling.

```text
cpp-repl> int twice(int x) {
          return x * 2; }
cpp-repl> twice(21)
(int) 42
cpp-repl> #include <iostream>
cpp-repl> std::cout << "hi" << std::endl;
hi
cpp-repl> %lib z
loaded: libz.dylib
cpp-repl> extern "C" const char* zlibVersion();
cpp-repl> zlibVersion()
(const char *) "1.2.12"
cpp-repl> struct Point { int x, y; int sum() const { return x + y; } };
cpp-repl> Point pt{1, 2};
cpp-repl> pt.<Tab>
sum  x    y
cpp-repl> %class Point
struct Point {  // size 8, align 4
  int x;  // +0, 4 bytes
  int y;  // +4, 4 bytes
  int sum() const;
};
```

Value expressions print by default, including expressions ending in `;`.
A `;` expression that yields a stream, such as `std::cout << x;`, prints only its own output.
`%set print_values = false` disables automatic result output. Clang's diagnostics go to
stderr, and the session stays usable after an error. Two guards cover clang 22
problems:
- An input that references a symbol the JIT can't resolve is rejected with
  `error: undefined symbol: ...` before it runs. Otherwise ORC would keep
  retrying the failed module on every later input.
- A `return` outside any braces is rejected, because it crashes the parser.

replxx is fetched with CMake `FetchContent`, pinned to commit
`2b248467112cbbc16f63fde38230fd7c7ffc55f1` (tag `release-0.0.4`).

## Build and test

Requires CMake >= 3.25 (presets), Ninja, Python 3 for the pty test, and LLVM/Clang
21 or 22 with development headers and CMake packages (`brew install llvm` on
macOS). The `default` preset builds with
Homebrew's clang against `/opt/homebrew/opt/llvm`, so the interpreter matches
LLVM's ABI. For another location, override `CMAKE_C_COMPILER`,
`CMAKE_CXX_COMPILER`, `LLVM_DIR` and `Clang_DIR`.

```sh
cmake --preset default
cmake --build --preset default
ctest --preset default
```

On Linux x86_64, use a matching Clang/LLVM installation and the Linux preset:

```sh
cmake --preset linux -DLLVM_DIR="$(llvm-config --cmakedir)"
cmake --build --preset linux
ctest --preset linux
./build-linux/cpp-repl
```

If Clang's CMake package is outside the normal search paths, also pass
`-DClang_DIR=/path/to/lib/cmake/clang`. LLVM 21 uses the REPL's formatter for
scalar values, pointers and C strings because its built-in value printer is
not implemented; LLVM 22 uses Clang's value printer.

LLVM 21/22 cannot mangle the name of anything declared inside a top-level
statement ([upstream fix](https://github.com/llvm/llvm-project/commit/5835ef200a1fdd0aa92578ee824772eea4143279))
and can crash on it. The REPL works around this for lambdas, so
`apply(5, [](int x) { return x * 2; })` and
`std::sort(v.begin(), v.end(), [](int a, int b) { return a > b; });` are safe.
A class or `static` variable declared directly in a statement block
(`{ struct S { ... }; ... }`) is not covered: declare it at top level instead.

Pass `-DREPLXX_EXAMPLE_BUILD_TESTS=OFF` to skip the tests (and googletest).

### Toolchain and standard library configuration

On Linux, `build-rhel.sh` selects the system `clang`/`clang++` from `PATH` by
default, builds, and runs **all** tests before installing. Use `--no-install`
to leave the installed executable alone:

```sh
./build-rhel.sh --no-install
./build-rhel.sh --toolchain /opt/toolchain/x86_64-2.6.32-v4 --no-install
```

The script asks the selected `llvm-config --cmakedir` for package locations,
including installations using `lib.llvm`. `--cc`, `--cxx`, `--llvm-dir`, and
`--clang-dir` override discovery. Use a fresh `--build-dir` when changing the
compiler, sysroot, GCC installation or C++ library. The embedded interpreter still requires LLVM/Clang
21 or 22; an older **GCC 8.5 standard library** is supported, including its
separate `libstdc++fs` archive. This does not add an LLVM 8 interpreter backend.

The selected compiler's Linux Clang config is detected automatically so its
GCC installation, sysroot and ABI flags also reach the JIT. Build and install
rpaths include the selected compiler's C++ runtime library directories, without
adding a sysroot's glibc directories to the host loader search. No loader
environment variables or hardcoded vendor paths are required. For other layouts,
override the settings explicitly (paths below are examples):

```sh
./build-rhel.sh --toolchain /opt/toolchain/x86_64-2.6.32-v4 \
  --sysroot /opt/toolchain/x86_64-2.6.32-v4/x86_64-1a-linux-gnu/sysroot \
  --gcc-install-dir /opt/toolchain/x86_64-2.6.32-v4/lib/gcc/x86_64-1a-linux-gnu/8.5.0 \
  --stdlib libstdc++ \
  --include-dir /path/to/project/include \
  --system-include-dir /path/to/vendor/include \
  --library-dir /path/to/vendor/lib64 \
  --default-arg=-std=c++17 --build-dir build-custom --no-install
```

`--sysroot`, `--gcc-toolchain`, `--gcc-install-dir`, `--stdlib`,
`--clang-config`, `--include-dir` and `--system-include-dir` configure both the
build and the JIT defaults. Include and library directories are repeatable;
`--library-dir` sets build link paths and build/install runtime paths.
`--default-arg` adds a repeatable JIT-only default. Use
`--default-arg=-nostdinc++` with explicit `--system-include-dir` entries to
replace the default C++ header search. `--resource-dir` selects builtin headers
for the **linked** Clang version, independently of the GCC header version.
Run `./build-rhel.sh --help` for the complete options.

Direct CMake builds expose the same JIT defaults:

| Cache variable | Meaning |
| --- | --- |
| `CPP_REPL_DEFAULT_COMPILE_OPTIONS` | Semicolon-separated list of default compiler arguments; paths with spaces stay one argument |
| `CPP_REPL_CLANG_CONFIG_FILE` | `AUTO` follows the build compiler on Linux; an absolute filename selects a config; empty disables detection |
| `CPP_REPL_CLANG_RESOURCE_DIR` | Builtin header directory; otherwise discovered from the selected Clang |
| `CPP_REPL_CLANG_EXECUTABLE` | Matching Clang used for builtin-header discovery and native symbol exports |
| `CPP_REPL_STDLIB_SUPPORT_LIBRARIES` | `AUTO` detects GCC Toolset nonshared support; alternatively a semicolon-separated list of additional archives, or empty to disable detection |
| `CMAKE_BUILD_RPATH`, `CMAKE_INSTALL_RPATH` | Additional library runtime directories; preserved alongside LLVM/compiler runtime paths |

Session compiler flags follow the configured defaults, so singular settings
such as `-std`, sysroot, GCC installation and resource directory can be
overridden at launch. An explicit `--config` replaces the detected vendor
config; `--no-default-config` disables that detected config. Defaults also apply
to editor analysis and per-source compilation scopes. On macOS, an explicit
config supplies the SDK and C++ header paths too; disabling default config files
alone keeps automatic SDK/header discovery.

```sh
./build-custom/cpp-repl --sysroot=/path/to/sysroot --gcc-toolchain=/path/to/gcc \
  -stdlib=libstdc++ -nostdinc++ -isystem /path/to/c++/headers \
  -isystem /path/to/c++/target-headers
./build-custom/cpp-repl --config=/path/to/session.cfg
```

Keep the C++ headers, runtime library, LLVM libraries and loaded native
libraries ABI-compatible. JIT flags select compilation settings; they do not
replace a C++ runtime that the process already loaded. To switch between
libc++ and libstdc++, build against a matching LLVM installation and select
the library at build time. A sysroot supplies headers and link inputs; the
REPL executes on the host and does not emulate another architecture or glibc.

One separate LLVM 21/GCC 15 JIT limitation remains: expressions that destroy
temporary `std::filesystem` objects can report unresolved inline destructors
(for example, `file_size(root / "file")`). The filesystem checks for toolchain
selection use named path objects. This configuration support does not repair
that separate destructor-emission issue.

## Run

```sh
./build/cpp-repl [options] [script.repl] [-- compiler flags]
./build/cpp-repl -std=c++20 -Iinclude        # unknown options are compiler flags
./build/cpp-repl setup.repl                  # run a script, then exit
./build/cpp-repl -e 'int x = 6;' -e 'x * 7'  # run inputs, then exit
```

`--help` and `--version` describe cpp-repl itself (the version line also names
the Clang/LLVM it is built on). Options: `-e`/`--eval <input>` (repeatable; C++ or
a `%command`), `--interactive` (stay in the REPL after a script or `-e`),
`--no-startup` (skip the `.cpp-repl/` startup scripts), `--restore` (see
[Session record](#session-record-restore-and-control)), `--json` (same section) and
`--history-size <n>`.
A script or `-e` run prints no banner, stops at the first failing input and exits
with status 1; a usage error exits with 2.

How the arguments are split, left to right: `--` ends option parsing, and
everything after it is a compiler flag. Otherwise an argument is one of
cpp-repl's own options, or a compiler flag, or the script. Clang's own option
table decides what a compiler flag is and how many arguments it takes, so
`-I dir`, `-isystem dir`, `-include file`, `-x c++` and `-Xclang arg` keep their
value out of the script slot, exactly as they did when every argument went to
the compiler. The script is the one remaining word that ends in `.repl`; any
other bare word is an error. Remaining ambiguity: a flag that Clang's table does
not know and that takes a separate value (`--frob x.repl`) cannot be told from a
switch followed by a script, so write `--frob=x.repl` or put it after `--`.
cpp-repl's own spellings (`-e`, `-h`, `--version`, ...) win over a compiler flag
of the same name; use `--` to pass such a flag to the compiler.

REPL commands start with `%` or `!`, and `$option` queries a session setting.
Other input is C++: it is highlighted, then compiled and run by the interpreter.

Percent commands other than `%set` can substitute shell output into their arguments using double
backticks. Each block launches `/bin/sh -c` in the REPL's current directory,
with its environment, and replaces the block with captured stdout. Trailing
newlines are removed; other newlines remain and separate arguments where the
command grammar permits. Stderr goes directly to the terminal. A failed shell
process reports its exit status and prevents the REPL command from running.
Child stdin is `/dev/null`, so scripts cannot consume subsequent REPL input.

```text
%lib ``./find_lib.sh``
%lib ``
  ./find_lib.sh
``
%add ``printf '%s\n' first.cpp second.cpp``
%add-path "``printf '/path/with spaces'``"
%add-compile-opt ``printf -- '-DVALUE=42'``
%clear
```

Enter continues an open double-backtick block, including blank lines; Ctrl+C
cancels it. The shell runs once on submission, including in startup scripts;
editing, highlighting and completion do not execute it. Quote the whole block
when its output is one argument containing spaces, using the destination
command's quoting rules. Multiple blocks run left to right. Captured output is
never expanded again. Ordinary C++ input and existing `cpp` backtick bodies
keep their literal contents; substitutions belong outside those bodies.
A substitution may produce at most 16 MiB; a longer output is an error and the
command does not run. Symbol names and regex filters given to `%syminfo`,
`%type`, `%asm`, `%ir`, `%ast`, `%libs`, `%libinfo` and `%symbols` may be at most 16,384
characters.

`%type <symbol or type>` prints a declared type without evaluating the symbol. Functions
use `(parameter types) -> return type`; a bare overloaded name prints one line
per overload. Qualified names, members, aliases and typed overload selectors use
the same AST lookup as `%syminfo`. Type-ids also accept template specializations,
alias templates, nested metafunction results (`::type`), and `decltype(...)`.
Include the relevant headers first. Spaces are accepted without quotes; quoting
the entire operand remains supported. Type-id queries print the resolved
canonical type and instantiate templates in a disposable compiler without
executing expressions or adding declarations to the session. A bare template
requiring arguments is not a type; supply its arguments. To inspect a trait's
value, enter its `::value` expression as ordinary REPL input.

```cpp
#include <type_traits>
%type std::remove_reference<int&>::type
// (int)
%type std::conditional_t<true, int, double>
// (int)
%type std::add_pointer_t<const int>
// (const int *)
```

```text
int x = 0;
%type x
(int)
int f(int x) { return x + 1; }
%type f
(int) -> int
! pwd
/my/path
! printf '%s\n' 'hello world' | tr a-z A-Z
HELLO WORLD
```

`! <shell-command>` (or `!command`) runs one physical line through `/bin/sh -c`
in the REPL's current directory and environment. Stdout and stderr stream to the
REPL unchanged, including output produced before a failure; a nonzero exit or
signal prints an error and returns to the prompt. Child stdin is `/dev/null`,
so commands cannot consume later REPL input. Each command has a separate shell;
`! cd /tmp` does not change the REPL directory. Shell quoting, pipes and redirects
are passed through verbatim. Editing and completion never execute the command.
A leading `!` selects the shell; parenthesize a C++ negation, such as `(!x)`.

- `%clear` - clear the screen and return to the prompt, preserving the session.
- `%lib [path ...]` - `dlopen` zero or more shared libraries, separated by
  blanks. A path containing `/` is opened directly; otherwise each
  `%add-path` dir is tried, then the system lookup, as `<name>`,
  `lib<name>.dylib` and `lib<name>.so` (e.g. `%lib z c++`). No argument lists
  the loaded libraries. A FIFO or other non-regular file, and an ELF file cut
  off before the end of a loadable segment, is rejected with an error instead of
  hanging or crashing the process.
  The native loader is tried first. If dependencies are missing, LLVM reads
  their names and the REPL tries the requesting library's directory, then
  `%add-path` directories, recursively. This supports sibling and nested
  dependencies without changing the library files or rebuilding them.
- `%add-path <path[:path...]>` - add one or more library search directories,
  separated by `:` (each must exist), e.g. `%add-path /opt/lib:~/lib`.
- `%compile-opts [file]` - show current global options or the effective options
  for a source file or header. Output includes the selected compilation
  database command, global flags, file flags, working directory, and combined
  flags, with aligned fields and terminal colors. With no filename, it also
  lists explicitly configured file overrides.
- `%add-compile-opt [file] <flags...>` - append flags globally or for one file.
  Omit the filename when changing globals. File flags take precedence over
  globals, and globals take precedence over compilation database options.
- `%use-compile-opts <file>` - use the file's compile settings as the session
  reference. This copies its database options and file overrides into the
  session defaults, retaining manual global flags. Relative database paths
  retain their original build-directory meaning; the REPL stays in its current
  directory. The file is not compiled or added to the session by this command.
  The defaults apply to later C++ input, hooks, and added files. Switching to
  another reference replaces the previous reference's settings. This is a
  snapshot: after changing a file's options, run the command again to refresh
  the session defaults. `%compile-opts` shows the selected reference, and a
  global `%set-compile-opts` replaces or clears it.
- `%set-compile-opts [file] [flags...]` - replace the flags for that scope.
  Globally, this replaces all global flags, including startup command-line
  flags. For a file, this replaces its database options and previously added
  file flags; global flags still apply. Supplying no flags clears that scope;
  an empty file replacement uses only global and built-in platform settings.
  Compile options can change the language standard upward, exception and RTTI
  support, `-fms-extensions`, struct packing, enum size, floating-point and
  visibility options, and similar settings, because Clang reads them for each
  input. Settings that Clang fixes when a session starts are rejected, by
  `%set-compile-opts` and `%add-compile-opt` with a message, and for a file
  from the compilation database by failing that `%add`: the source language
  (`-x c`, `-x objective-c++`, OpenCL, CUDA), `-fopenmp`, `-fmodules`,
  sanitizers, `-fno-builtin`, `-ffreestanding`, `-fms-compatibility`,
  `-funsigned-char`, `-fshort-wchar`, `-mlong-double-*`, the exception-handling
  model, and a standard below C++11. Start cpp-repl with such flags on its
  command line to use them for the whole session; a global `%set-compile-opts`
  that would drop one of them is rejected too, so use `%add-compile-opt`.
  Changes affect future compilation, including interactive C++ and hook
  bodies for globals. Existing declarations, objects, and compiled hooks
  remain in the session; added files are not automatically recompiled.
  Updates are validated before being stored, and rejected updates preserve
  the previous options.
  A filename is the optional first word before the flags; there is no `--`
  separator. Quote filenames, include directories, or flag values that contain
  spaces. Single/double quotes and backslash escapes group compiler arguments;
  expansion and command execution require explicit double-backtick blocks.
  Relative manual include paths resolve from the directory where the command is entered,
  even when the database command uses a different build directory. File
  settings can be recorded before the source file exists. For filenames
  beginning with `-`, use `./-filename.cpp`.

  ```text
  %compile-opts
  %add-compile-opt -std=c++20 -I "include directory"
  %add-compile-opt src/point.cpp -DTRACE_CALLS=1
  %set-compile-opts src/point.cpp -std=c++20 -DTRACE_CALLS=2
  %compile-opts src/point.cpp
  %use-compile-opts src/point.cpp
  %set-compile-opts -std=c++17 -DGLOBAL_VALUE=42
  %set-compile-opts src/point.cpp
  %set-compile-opts
  ```

- At startup, the REPL loads scripts from **directories** in this order:
  first `~/.cpp-repl/` for user defaults, then the nearest project `.cpp-repl/`
  found in the startup directory or its ancestors. Only the nearest project
  directory is loaded; discovery stops at the user's home directory or the
  filesystem root. The user directory is loaded once, including when the
  project path is a symlink to it.
  Name each script `<number>-<name>.repl`, for example:

  ```text
  ~/.cpp-repl/
    0-options.repl
    2-types.repl
    10-helpers.repl
  ```

  Scripts execute in numeric order within each directory before the first
  prompt (`2` before `10`); all user scripts finish before any project script,
  regardless of their numbers. Project commands can append to user flags or
  replace them with `%set-compile-opts`.
  Leading zeros are allowed, and equal numbers sort by filename. Other files
  and subdirectories are ignored. A missing directory is silently ignored.
  An ordinary file at `~/.cpp-repl` reports an error; put startup inputs in
  numbered scripts inside the directory instead.

  Each script accepts C++ and `%commands`, just like the prompt, including
  multiline C++ and hook bodies with blank lines. Use C++ `//` or `/* */`
  comments; `#include` and other preprocessor directives remain C++ input.
  Use `%add` to load source/header files. Commands and C++ run in one shared
  session. User scripts resolve relative paths from the directory where the
  REPL starts. Project scripts resolve them from the project root containing
  `.cpp-repl/`, even when launched from a subdirectory. The prompt returns to
  the original working directory after project scripts finish. Use `~/` or
  absolute paths in user scripts to make them independent of the startup
  directory.

  For example, `~/.cpp-repl/0-options.repl`:

  ```text
  %use-compile-opts ~/workspace/project/src/main.cpp
  %add-compile-opt -std=c++20 -DREPL_SESSION=1
  %compile-opts
  ```

  `~/.cpp-repl/2-types.repl`:

  ```cpp
  #include <iostream>
  ```

  `~/.cpp-repl/10-helpers.repl`:

  ```text
  %add ~/workspace/project/include/common.hpp
  %add "~/workspace/project/src/session helpers.cpp"
  ```

  Project-specific settings can instead live in
  `~/workspace/project/.cpp-repl/0-options.repl`:

  ```text
  %use-compile-opts src/main.cpp
  %add-compile-opt -DPROJECT_SESSION=1
  %add src/session_helpers.cpp
  ```

  The options script runs before either later script. Start the REPL from the
  project directory so its `compile_commands.json` is discovered. Errors report
  the script path and input's starting line; later inputs and scripts still
  run. An unfinished C++ or hook block is reported at that script's end, and
  loading resumes with the next script. `%quit` exits immediately, skipping
  later inputs and scripts.

- `%source <file.repl>` - run C++ and REPL commands from a script in the current
  session. Quote paths with spaces. Relative paths use the session's working
  directory. Execution stops at the first error and cancels any uncommitted
  definitions prepared by the script.
- `%edit` - open a new, empty temporary `.cpp` file with `$EDITOR`. After the
  editor saves and exits successfully, read and run its contents as C++ input
  in the current session, then delete the temporary file. Existing session
  declarations and compile options are available. The file is created under
  `$TMP` when set, otherwise the system temporary directory (including `$TMPDIR`).
  Set the editor before starting the REPL, for example `export EDITOR=vim` or
  `export EDITOR="code --wait"`. Editor arguments and shell quoting are supported;
  GUI editors must use their wait option so they do not return before editing
  finishes. An unset or empty `$EDITOR` reports an error. Empty input leaves
  the session unchanged. Incomplete input (an unclosed bracket, string or
  comment, or a trailing operator) is reported as an error and not run. An
  editor failure does not run the file; temporary
  files are also deleted on editor, read, or compilation failure. Edited input
  is retained in the session, not registered as a file for `%add` or `%reload`.
  It is recorded as one C++ input, so `%history`, `%save`, `%undo` and
  `--restore` see it. `--json` refuses `%edit`, because the output stream and
  the terminal are not the editor's. It is never paged.

- `%add [file|dir|glob ...] [--recursive] [--exclude <regex>] [--from-db] [--dry-run] [--keep-going] [--verbose] [--with-main] [--no-probe]` -
  parse and run C++ source files in the session, as if
  each were `#include`d. Diagnostics then point into the file, and its own
  `#include "..."` lines resolve next to it. Each file can be added once. Its
  functions, variables and classes can be used, completed and shown with
  `%class` like typed input. With no argument it lists the added files.
  Earlier declarations remain available after a failed input; see the
  [include recovery example](examples/include-recovery/README.md) for the
  checked reproducer and compiler-state limits.
  Rejected inputs containing `using namespace` also recover from parse errors
  and missing symbols. Previously included headers remain usable across failed
  additions with per-file options and retries. Recovery is limited to top-level
  lookup: Clang can retain declarations and using-directives nested inside
  namespaces after rejection, affecting later lookup or failing to execute.
  At startup, the REPL searches the current directory and its ancestors for
  `compile_commands.json`, also checking `build/` and `build-linux/` at each
  level. The first database found is validated and loaded once using Clang
  Tooling; malformed JSON reports its path and prevents startup. The startup
  message names the selected database.
  Each added file uses its exact compile command. If it has no entry, a C++
  entry from the same directory supplies the options, preferring a matching
  filename stem and then alphabetical order. This also covers headers and
  `.cc`, `.cxx`, and other C++ extensions. Files without a matching entry or
  same-directory fallback use the REPL's normal options; missing files still
  report an error.
  The database is indexed by file and by directory when it is loaded, so adding
  thousands of files does not search every entry for each one.
  Include directories, definitions/undefinitions, language settings such as
  `-std=c++20`, forced includes, and macro includes apply while adding that
  file. Relative paths resolve against the compile command's directory;
  command-line REPL flags override database flags. Both JSON `command` and
  `arguments` forms and compiler response files are supported. Output and
  dependency-file flags are removed, and the REPL's directory, live objects,
  and hooks are preserved, including after a failed addition.
  Files still share one persistent AST: already parsed headers and declarations
  remain in the session. Compilation databases supply preprocessing and language
  settings; warning policy, optimization, debug emission, linker options, and target code generation
  remain controlled by the running JIT. Commands for incompatible targets,
  per-file PCH, or VFS overlays report an error.
  See the [compilation database example](examples/compilation-database/README.md)
  for a checked demo of per-file entries, same-directory fallback, and choosing
  an entry as the session defaults.

  **Block add.** More than one operand, a directory, a glob (`src/*.cpp`) or any
  option adds the files as one batch, instead of one at a time. A single plain
  file behaves as before. Directories give their C++ sources
  (`.cpp .cc .cxx .c++ .cp .C`), sorted; `--recursive` descends into
  subdirectories (not `.dot` ones), `--exclude` drops paths matching a regex
  (`--exclude "_test|_fuzzer"`), and `--from-db` takes the translation units
  `compile_commands.json` lists under the given directories (all of them with
  no directory). Files that define `main` are skipped with a note unless
  `--with-main`. `--dry-run` prints the file list and how it groups by compile
  options, and adds nothing.

  The batch parses every file first, each as its own input so diagnostics and
  `%reload` keep working and shared headers are parsed once. It then checks
  undefined symbols against the whole batch, the session and loaded libraries,
  links the files into one module and runs it. File order does not matter,
  files can call each other in both directions, and static initializers run in
  list order. Files with identical compile options share one options scope.

  Names a file declares without external linkage (`static` functions and
  variables, anonymous-namespace members, file-scope typedefs) belong to that
  file: two files can each define `static int scale()`, and each calls its
  own. The other files do not see these names, also when one file is reloaded,
  but the prompt does once the batch is added: after adding a file with
  `namespace X { namespace { int x = 0; } }`, `X::x` reads and writes the
  variable the file's own functions use. A name that two files declare this
  way is ambiguous at the prompt, and the error lists both. What a file
  imports (`using namespace`, using-declarations, namespace aliases) stays
  with the file, and macros a file defines itself do not leak into the next
  file either.

  Without `--keep-going`, one failing file fails the whole command and the
  session is left as it was. With it, the files that load are kept, and files
  that need a failed file are reported as failed too. The summary reads
  `added 187 of 200 files (13 failed)` with the first error of each failed
  file, parse errors before missing symbols; `--verbose` prints every
  diagnostic as it happens. By default a trial pass first parses the files in
  a forked child process, so a file that Clang rejects, or crashes on, cannot
  damage the session (Clang's recovery from a rejected input can lose system
  typedefs such as `uint8_t`). `--no-probe` skips it: the files are parsed
  once, and a failure relies on that recovery. An `#include` that no search
  directory can satisfy is reported without parsing the file, and so is a file
  that uses a `thread_local` variable only a native library defines (such as
  `std::call_once` with libstdc++), which the JIT cannot link. Limit: a class
  whose first non-inline virtual function is defined in an added file cannot
  be used at the prompt afterwards (`duplicate definition of symbol
  '_ZTV...'`), the same as after a single `%add`.
- `%reload [path ...]` - reread previously added C++ files and their user
  headers, using each file's current compile options. With no arguments it
  reloads all added files. Edits are also detected automatically before the
  next C++ input; there is no background execution while you are editing.
  A file whose size, inode, modification time and change time are unchanged since
  its text was last compared is not read again, so many added files cost a
  `stat` each per input; a file changed within the last two seconds is compared
  by content until it ages past that margin.
  Syntax or unresolved-symbol errors preserve the last working definitions
  and macros. Initializers run again on a successful reload; external effects
  from executed C++ cannot be undone.
- Ordinary C++ definitions can be entered again at the same prompt: classes,
  functions, variables, aliases, enums and templates use the newest definition
  in subsequent inputs. For example:

  ```cpp
  class A { public: int value() { return 1; } };
  A old;
  class A { public: int value() { return 2; } };
  A current;
  current.value()  // 2
  old.value()      // 1
  ```

  Existing objects, pointers and compiled callers keep their original types
  and definitions, including after file reload. Create new objects/callers to
  use the new version; values of an old class type do not become instances of
  its new definition. Retaining old versions uses memory until the session
  ends. Standard C++ rules still apply within class bodies and to explicit
  template specializations; C linkage and precompiled library ABI changes
  cannot be versioned this way.
- `%class [name]` - show a class defined in the session: its bases and
  members as declared, its size and alignment, and each field's offset and
  size, all read from the interpreter's AST. A name can be qualified
  (`geo::Vec2`) or a typedef. With no argument it lists the classes from user
  code: your inputs, `%add`-ed files and their own headers. Classes from
  system headers (the standard library, the SDK) are left out.
- `%methods <name> [access public|private|protected|all] [include-parents true|false]`
  and `%fields <name> [access public|private|protected|all] [include-parents true|false]`
  list methods or data members of a class, struct or union already parsed in
  the session. Names can be qualified or typedefs, as with `%class`.
  Defaults are `access all` and `include-parents false`; options may appear in
  either order. Output groups fully qualified member names and types under
  their declaring record, with the record itself first and bases traversed
  depth first in declaration order. Each ancestor appears once, including in
  diamond hierarchies. Access filters use the member's declared access, even
  through private inheritance. Fields include static data members; methods
  include declared constructors, destructors, operators, overloads and method
  templates. Compiler-generated implicit members, nested types and inherited
  `using` declarations are omitted. An empty group says `no matching methods`
  or `no matching fields`. Queries read the retained AST without executing code.
  See [the manual example](examples/record-members/README.md).
- `%mock <signature> [in <caller signature>] cpp\`<body>\`` - replace a function or method body.
- `%pre <signature> [in <caller signature>] cpp\`<body>\`` - run immediately before each call.
- `%post <signature> [in <caller signature>] cpp\`<body>\`` - run after a normal return, including a
  return from a mock. For non-void functions, `result` holds the return value
  and can be changed. Post hooks do not run when a call throws.
- `%restore [signature [in <caller signature>]]` - remove the selected function or method's mock and
  both hooks together, restoring calls to its original body. Without a signature,
  remove all mocks and hooks in the session.
- `%try <C++ code>` - run one line of C++ in a forked child so a crash or its side effects never
  reach the session; see [Faults in executed code](#faults-in-executed-code).
- `%hooks` - list all active mocks and hooks with their kind (`%mock`, `%pre`
  or `%post`), registered signature and full original C++ body in `cpp\`...\``
  syntax. Multiline bodies preserve their whitespace and comments. Cleared and
  restored entries are omitted; an empty session prints `no active mocks or hooks`.
- `%libs [all] [regex]` - list loaded library names, including dependencies;
  no paths, columns or counts. System libraries are hidden by default, using
  the same locations as `%symbols`; `%libs all` includes them. An optional regex
  filters names, including after `all` (for example `%libs all '^libc[.]'`).
  Quote `'all'` to use that word as a regex instead of an option. Bare `%lib` lists only
  libraries explicitly loaded with `%lib`, also as names only.
- `%paths` - show added library directories in search order, executable and loaded
  library RPATH/RUNPATH entries, loader environment variables and dependency
  fallback rules. Output is aligned and colored in terminals. OS loader caches
  and system defaults remain loader-managed; environment values shown are the
  current process values, which the native loader may have cached at startup.
- `%libinfo <library>` - show a loaded library's full path, recorded version,
  base address, architecture, dependencies and ABI metadata. Accepts a name,
  full path or regex. Linux shows the running glibc version and recorded
  GLIBC, GLIBCXX, CXXABI and other version requirements/definitions. macOS
  shows Mach-O current/compatibility versions, install name and UUID, including
  metadata available from loaded dyld-cache images. Missing metadata is labeled
  unavailable or not recorded; a SONAME is not treated as a package version.
- `%demangle <symbol>` - print the readable C++ name of a mangled symbol using
  LLVM, without requiring its library to be loaded. Accepts Linux `_Z...` and
  macOS `__Z...` names; plain or unrecognized names are printed unchanged.
  For example, `%demangle _Z3addii` prints `add(int, int)`, and
  `%demangle __ZN5Point3incEi` prints `Point::inc(int)`. Quote names containing
  spaces. Tab completion and `%help` include the command; startup scripts can
  use it too.
- `%asm <symbol>` - dump machine assembly for an emitted function or method,
  with instruction addresses and offsets. Examples: `%asm add`,
  `%asm Calculator::add`, `%asm 'Calculator::add(int) const'`, or `%asm _Z3addii`.
  A plain name shows all overloads; a typed signature or mangled name selects one.
  Quote operands containing spaces. Session functions and loaded native library
  functions are supported; native exports do not require headers. Inspection
  never calls the function. For session functions routed through hooks, this
  shows the preserved original body and identifies its code symbol. Inline
  functions that have not been emitted, unresolved declarations, and native
  images without available function bounds produce an explicit diagnostic.
  Disassembly uses symbol bounds, including any trailing alignment padding,
  and does not stop at the first return instruction.
- `%ir <symbol>` - print the LLVM IR Clang generates for a function or method
  defined in the session: a header line (`IR: add (int, int) -> int`), the
  `define ... { ... }` text, then the attribute groups, string constants and
  metadata it refers to. Names resolve as for `%asm`: a plain name shows all
  overloads, a typed signature, `Class::method` or a mangled name selects one.
  The IR is emitted again from the retained AST into a module of its own, so
  nothing is stored per input, the JIT is not touched and the function is not
  called; it equals the body handed to the JIT before hook routing is added.
  It works for functions from included headers and `%add` sources (also the
  batch form), for inline functions and members that nothing has used yet, and
  for constructors and destructors (shown as the base-object variant, `C2`/`D2`,
  when Clang emits no separate complete-object one). Of a redefined function
  it shows the current definition. A function with a `%mock`, `%pre` or `%post`
  hook shows its original body and lists the hooks, with the code symbol
  `%asm` disassembles. Mangled names inside the IR keep the
  `__cpp_repl_version_N` namespace that carries redefinitions. Function
  templates have IR only per instantiation; declared-only functions and
  symbols that live in a loaded library report that there is no IR (use
  `%asm` for the latter).
- `%ast <symbol>` - dump Clang's AST of a declaration: a function or method
  (the definition with its body when there is one), a class, variable or alias.
  Names resolve as for `%ir`. Colours follow `NO_COLOR`, `%set theme` and the
  terminal like other inspection output. A namespace is not dumped (name a
  member), and library-only symbols have no AST.
- `%syminfo <symbol>` (also `%info`) - inspect a qualified C++ name (such as `Calculator::add`),
  a mangled name, or a JIT symbol. Shows aligned fields for the declaration,
  type, linkage, definition, source location and available address. Functions
  also show the preserved original body and active global or caller-specific
  hooks. All overloads are shown separately. Variables, classes, fields, aliases
  and namespaces are supported; types also show size/alignment where available.
  Native exports can be inspected without headers. Definition/resolution state,
  undefined imports, parsed source references, import slots and supported direct
  calls in the defining image are shown. Quote names with spaces, for example
  `%syminfo 'Point::inc(int)'` or `%syminfo 'add(int, int)'`.
  Typed signatures also select overloads from session declarations, including
  functions loaded with `%add`. Supply parameter types without parameter names
  or argument expressions; method `const`/`volatile` and reference qualifiers
  distinguish overloads. Declared aliases and canonical parameter type spellings
  may be mixed per parameter. Reference parameters accept prefix/postfix cv
  spellings for aliases too, preserving pointer-level qualifiers and the
  distinction between `&` and `&&`. Queries read AST metadata without parsing
  or executing C++ input.
- `%generate-defines <file> [--tu <source>] [--output <file.repl>] [--update]` -
  parse a C++ source or header before adding or including it, and generate
  editable `%define` entries for missing dependencies. Without `--output`,
  preview the report and script. Analysis runs in an isolated child process:
  it does not execute initializers or change the live AST, macros, or JIT.
  The selected compilation database entry and effective flags appear in the
  report; `--tu` selects a source's compilation context for a header.
  Replay scripts with the same compilation database and configured flags;
  inherited header contexts are written explicitly as `--tu` in the script.
  Referenced candidates are distinguished from unresolved emitted dependencies;
  declarations without references are omitted, resolved providers are excluded,
  and unsupported targets/support symbols are reported separately.
  Generated `%define` entries return default values, use empty `void` bodies,
  or throw `std::runtime_error("not implemented")` when no default return is
  available and the function can throw. Variables and constants get default
  initializers where available. The report marks entries that need manual definitions.
  The script prepares declarations first and commits only after the definitions.
  New output files never overwrite existing files. `--update` preserves edited
  definition regions and handwritten text, fills untouched legacy placeholders,
  adds new entries, and comments stale
  entries when their types change or their dependencies disappear. Keep the
  generated region markers intact. Updates require the same input and `--tu`
  context and reject symlinks and handwritten files. Analysis is bounded to
  60 seconds and a 16 MiB report. Existing added files can also be scanned
  before `%reload`; the scan does not reload the live code.
- `%prepare-defines <file> [--tu <source>]` - parse and retain a source or header
  without executing it. Its declarations are available to subsequent `%define`
  commands, including when the header's own initializers need missing symbols.
  These definitions are staged without running their initializers or publishing
  native exports. While a batch is pending, ordinary C++ and other state-changing
  commands are rejected; comments, `%help`, and `%quit` remain usable.
  An already-added input is prepared as a reload; cancellation restores its
  prior definitions and successful commit preserves previously compiled callers.
  Explicit header `--tu` selections are retained for later reloads.
- `%commit-defines` - link the prepared input and staged definitions together,
  check dependencies, then execute them. Definition initializers run before the
  source's initializers, each once. Missing dependencies leave the whole batch
  unexecuted so more `%define` commands can complete it. Successful commit adds
  the input to `%add`'s source list and publishes staged native exports.
- `%cancel-defines` - discard an unexecuted batch and restore source macro state.
  Failed bodies/initializers can be corrected before commit. Native publication
  failures after successful execution explicitly report that the batch committed;
  executed external effects cannot be undone. An unexpected failure after JIT
  execution starts requires restarting the session. Pending batches are cancelled
  on normal exit. See the [undefined-definitions example](examples/undefined-definitions/README.md)
  for a header with missing initializer dependencies and a reusable startup script.
- ``%define <symbol> cpp`initializer` `` - provide a missing definition for a
  declared global variable or static data member. Clang supplies the actual
  type and declarator; you supply any valid C++ initializer, including function
  calls, constructed objects, arrays, pointers, references, and multiline
  expressions. Names and values are not built into the implementation. Private
  static members are defined through ordinary C++ member-definition rules.
  Existing C++ definitions and loaded-library storage are preserved: the
  command rejects a duplicate without executing its initializer. Missing
  declarations and invalid initializers report errors, and a rejected
  initializer can be corrected and retried.
  For example, after loading a header declaring `app::State::value`:

  ```text
  %symbols undefined
  %define app::State::value cpp`make_value()`
  %syminfo app::State::value
  ```

  Put header declarations in an earlier numbered `.repl` script, definitions
  in the next, and `%add` inputs which use them afterward. `%lib` supplies
  existing exported data from native libraries; `%define` creates storage
  in the REPL's JIT and publishes its address to the native loader. Load a
  library's header, `%define` its missing data, then `%lib` the original library.
  No user-written shim or rebuild of the supplied library is required. Clang
  generates temporary native export metadata pointing at the same JIT storage;
  it does not create a second object or run its initializer again. The library
  file retains its undefined imports. The configured Clang executable must be
  installed. Thread-local storage cannot be published this way and is rejected
  before initialization. If native publication fails after initialization, the
  error explicitly reports that the variable remains defined in the session.
  The [unresolved-library example](examples/unresolved-library/README.md)
  demonstrates a final shared library retaining undefined static members,
  resolved by `%define` before loading that single supplied library.
  See [the configured static-member example](examples/static-members/README.md)
  for numbered startup scripts, a native library, and recorded Mac/Linux runs.
- ``%define <signature> cpp`body` `` - define a missing free function or static/
  non-static method and publish its actual JIT address before `%lib` loads a
  library which imports it. Supply the qualified name, parameter types and
  names, and member `const`/`volatile`/reference qualifiers; the return type is
  optional. Clang derives the return type, parameter declarators, exception
  specification and mangled name from the existing declaration. For example:

  ```text
  %add include/api.hpp
  %define app::adjust(int x) cpp`return x + 7;`
  %define app::adjust(double x) cpp`return x * 2.5;`
  %define app::Worker::hidden(int x) const & noexcept cpp`
  return this->value_ + x;
  `
  %define app::Worker::scale(int x) cpp`return x * 3;`
  %lib supplied_consumer
  ```

  Bodies contain ordinary C++ statements, with `this` and direct access to
  private members inside real member definitions. Clang compiles the actual
  function/method, preserving native C++ argument and return conventions,
  including references, function pointers, aggregate and `std::string` values.
  Overloads are selected by canonical parameter types and member qualifiers.
  Unnamed parameters get `arg0`, `arg1`, etc.; use qualified, accessible type
  names in signatures. The declaration determines `noexcept`, even if omitted
  from the command. Empty bodies are allowed for `void` functions.

  Concrete template instances are supported, including methods on class
  template instances, declared method specializations, and function template
  instances. For example:

  ```text
  %define std::string Person<int>::getName() const cpp`return "Sample";`
  %define describe<int>(int value) cpp`return std::to_string(value);`
  ```

  Clang selects the overload using parameter types,
  member qualifiers, and the return type when provided; the REPL supplies the
  required `template<>` prefixes. Define an instance before its first use.
  Runnable examples are in `examples/template-callables`.

  As with variables, the user supplies no shim and never rebuilds or relinks
  the supplied library: generated temporary native metadata exports the JIT
  address, while imports in the original file remain undefined. Define
  dependencies first; unresolved bodies fail without poisoning later inputs.
  Existing definitions and resolved native implementations are rejected.
  Constructors, destructors, operators, dependent primary-template patterns,
  constexpr functions, variadic functions, pure virtual declarations, internal
  linkage, and non-default calling conventions are unsupported and report
  errors. Signature parsing supports qualified template-ids, ordinary
  parameter declarators and optional `const`, `volatile`, `&`, `&&`, `noexcept`;
  computed exception specifications and other suffixes are rejected.
  If publication fails after compilation, the error states that the callable
  remains defined in the session. Native consumers must stay within the
  interpreter session's lifetime and use compatible headers, target and C++
  standard-library ABI.
  See [the configured callable example](examples/unresolved-callables/README.md)
  for one supplied library, numbered startup scripts, loader-failure checks,
  native-call verification and unchanged-file hashes on Mac and Linux.
  Non-pure virtual methods and concrete overrides are supported using the
  existing declaration's qualified name, without adding `virtual` or `override`
  to the command signature. Clang emits the method and its required vtables,
  RTTI, and adjustment/covariant thunks; `%define` publishes native-visible
  definitions of those support symbols alongside the method's code address.
  Each method and its support symbols are published together in one native
  metadata image; failed publication does not leave a partial set of new native
  exports. As with other callable definitions, a compilation that already
  succeeded remains defined in the JIT after a publication error; start a fresh
  session to retry after fixing that environment error.
  This supports native-owned and JIT-owned vtables, multiple/virtual inheritance
  and covariant returns. Hidden support symbols retain their original visibility.
  Define dependent methods first, including other undefined virtual slots,
  before the key method that emits a class's vtable. A pure virtual declaration
  stays pure; supply an already-declared concrete override in the derived class.
  [The virtual-method example](examples/unresolved-virtuals/README.md) provides
  manual tests for a non-pure virtual method and a concrete override, both called
  by one unchanged native library after startup definitions.
- `%symbols [all] [undefined] [lib <regex>] [name <regex>] [max <count|all>]` - list loaded native exports
  and emitted session functions/globals as demangled, fully qualified C++ names
  only, one per line, with no columns or counts.
  Add `undefined` to list unresolved user declarations and unresolved imports
  from loaded libraries instead. This finds missing static data members even
  before an expression references them. Names already resolved from a library
  or defined in the session are omitted; regex filters still apply, including
  `lib '<session>'` for parsed declarations. `all` includes system libraries.
  System libraries are hidden by default; `%symbols all` includes them.
  System locations are `/System/`, `/Library/Apple/`, `/usr/lib/`, `/usr/lib64/`,
  `/lib/`, `/lib64/` and Homebrew's `/opt/homebrew/`, `/usr/local/Cellar/` and
  `/usr/local/opt/` (plus Linux's virtual runtime image).
  The `all`, `lib` and `name` options can appear in any order; filters still apply
  with `all`. A `lib` filter alone does not reveal system libraries.
  Only the first 1000 names are listed, followed by a `... N more` line; `max 50`
  changes the count and `max all` (or `max 0`) lists everything. The export
  table and demangled names of each library are kept in memory (about 320 bytes
  per export with long C++ names, 120 MB for 380,000) until the library is unloaded
  or its file changes, so repeated `%symbols`, `%syminfo` and `%asm` do not parse
  the library again.
  Tab after `%syminfo` or `%asm` also completes the exports of loaded libraries,
  one scope at a time (`big::` before `big::module::`), even without headers.
  Use `lib '<session>'` to select session definitions.
- `%help` - list the commands.
- `%quit` - exit (Ctrl+D also exits; plain `quit`/`exit` are C++ input).

Grammar (see `src/commands.hpp`):

```
lib       := "%lib" { path }
libs      := "%libs" [ "all" ] [ regex ]
paths     := "%paths"
libinfo   := "%libinfo" library
edit      := "%edit"
add       := "%add" { path | option }
option    := "--recursive" | "--from-db" | "--dry-run" | "--keep-going" | "--verbose"
            | "--with-main" | "--no-probe" | "--exclude" regex
reload    := "%reload" { path }
compile-opts := "%compile-opts" [ file ]
add-compile-opt := "%add-compile-opt" [ file ] flag { flag-or-value }
set-compile-opts := "%set-compile-opts" [ file ] { flag-or-value }
use-compile-opts := "%use-compile-opts" file
class     := "%class" [ name ]                  name := ident { "::" ident }
members   := ("%methods" | "%fields") name [ "access" access ]
             [ "include-parents" ("true" | "false") ]
access    := "public" | "private" | "protected" | "all"
hook      := ("%mock" | "%pre" | "%post") signature [ "in" signature ] "cpp`" body "`"
restore   := "%restore" [ signature [ "in" signature ] ]
try       := "%try" cpp-code                   single physical line
hooks     := "%hooks"
info      := "%info" symbol
syminfo   := "%syminfo" symbol
type      := "%type" (symbol | type-id)
asm       := "%asm" symbol
ir        := "%ir" symbol
ast       := "%ast" symbol
shell     := "!" shell-command                 single physical line
demangle  := "%demangle" symbol
define    := "%define" (symbol | signature) "cpp`" (initializer | body) "`"
symbols   := "%symbols" [ "all" ] [ "undefined" ] [ "lib" regex ] [ "name" regex ]
             [ "max" (count | "all") ]
add-path  := "%add-path" path { ":" path }     blanks around ':' are allowed
help      := "%help"
quit      := "%quit"
path      := '"' chars '"' | word              quote paths that contain blanks
```

For example, after loading the points example library:

```text
%symbols lib libpoints
%symbols lib libpoints name '^Point::'
%symbols name '^add\(int, int\)$'
%symbols lib '<session>' name '^demo::'
%symbols all
%symbols all lib 'libc[.]|libSystem' name '^malloc$'
%libs libpoints
%libs all
%libs all 'libc[.]|libSystem'
%paths
%libinfo libpoints
%syminfo 'Point::inc(int)'
```

Filters are case-sensitive ECMAScript regular expressions, searched within the
full library path and the readable symbol name. Both filters must match when
supplied together, in either order. Single or double quotes group expressions
containing spaces; backslashes are preserved. An empty regex matches everything.
Invalid regexes report an error and leave the session usable. Names are sorted
and deduplicated; a filter with no matches produces an empty list.

Lists and detail blocks use terminal colors automatically. Labels are aligned,
names/labels are cyan, addresses are yellow, and resolved states are green.
Piped output contains no color escapes; `NO_COLOR` (set to a non-empty value),
`TERM=dumb` or `%set theme = none` disables color (see [Colors and themes](#colors-and-themes)).
Symbol kinds belong in `%syminfo`, keeping list output easy to copy.

Reference sites are explicitly partial: parsed source expressions, native import
slots, and supported native calls in the exporting image. Indirect calls, inlined
calls, hidden callers and calls in other native images may be absent. Direct-call
scanning is skipped for images with more than 2048 exports and is reported as
such. A zero count means no known sites, not proof of no references. Source
locations inside precompiled libraries require matching debug/source data and
are not invented from addresses. Inspection never installs a hook.

Native exports can be listed before including any headers. Binary export metadata
identifies functions and variables; including a library's declarations also lets
the REPL identify methods, constructors and destructors. Vtables and type-info
exports get their own kinds. Hidden/stripped symbols, undeclared C signatures,
and class/namespace types without runtime symbols cannot be reconstructed from
exports. Session declarations without emitted definitions are omitted.
Native enumeration is enabled by default on macOS ARM64 and Linux x86_64;
`-DREPLXX_RUNTIME_SYMBOLS=OFF` retains session-only listing. Native inspection uses
LLVM Object with the OS loader APIs (dyld on macOS, `dl_iterate_phdr` on Linux).

For example, `%info demo::add` produces a plain-text block with aligned labels:

```text
Symbol: demo::add
  Kind        : function
  Declaration : int demo::add(int a, int b)
  Type        : int (int, int)
  Mangled     : _ZN4demo3addEii
  Linkage     : external
  Definition  : yes
  Location    : input_line_1:1:22
  Address     : 0x...
  Original IR : __cpp_repl_original_1
  Original    : 0x...
  Hooks       : none
```

Addresses vary per session. `Address` is the public entry point; `Original` is
the preserved body before mocking. For library targets, `Address` and `Original`
refer to the exported native function; `Routing IR` and `Routing` identify the
separate JIT entry used by REPL calls. An inline method that has not been emitted,
or an unresolved declaration, reports an unavailable address. A field requires
an object; types and namespaces have no address. `%info` does not call the
inspected function or evaluate an expression. Tab completes session symbol names.

Input that breaks the grammar (unknown command, missing or empty path,
arguments to `%help`/`%quit`, unterminated quote) prints the error and the
usage, and runs nothing.

A `%` line submits on Enter, except an open `cpp\`` block, which continues
until the closing backtick. Backticks inside C++ strings and comments are
ordinary content. These blocks also work in piped input.

### Function mocks and hooks

Define or `%add` the target first, then use its qualified name and parameter
types to select an overload. The return type is optional; when supplied it
must match. Include `const`, `volatile` and reference qualifiers for methods.
Name parameters in the signature to use them in the body (unnamed parameters
are exposed as `arg0`, `arg1`, etc.). Names can differ between hooks.

```text
cpp-repl> int twice(int x) { return x * 2; }
cpp-repl> %pre twice(int x) cpp`x += 1;`
cpp-repl> %mock twice(int x) cpp`
          return x + 10;
          `
cpp-repl> %post twice(int x) cpp`result *= 2;`
cpp-repl> twice(3)
(int) 28
cpp-repl> %mock twice(int x) cpp``
cpp-repl> twice(3)
(int) 16
```

Each target has one pre hook, one mock and one post hook; setting one again
replaces it. An empty body (`cpp\`\``) clears only that hook. Execution order
is pre → mock (or original body) → post. Pre hooks can change arguments before
the body runs. Hooks also apply to earlier compiled callers, recursive calls,
function pointers and virtual calls within the session. Failed updates keep
the previous hooks active.
Use `%restore twice(int x)` to clear all three at once; it also succeeds if
the selected target already has no hooks. Restoring one overload leaves other
overloads unchanged. After a function is redefined, callers compiled earlier
still reach its previous definition; `%restore` clears the hooks on those
earlier definitions too. Bare `%restore` clears every mock and hook in the session;
functions, objects and other session declarations remain available.
The interpreter disables function inlining to preserve these call boundaries,
including when compiler optimization is requested.

To change only calls made directly inside one function or method, add
`in <caller signature>`. Target and caller signatures both select exact
overloads, with the return type optional:

```text
cpp-repl> int add(int x) { return x + 1; }
cpp-repl> struct Calc { int inc(int n) { return add(n); } int double_it(int n) { return add(n)*2; } };
cpp-repl> Calc calc;
cpp-repl> %mock add(int x) in Calc::inc(int n) cpp`return 100;`
cpp-repl> calc.inc(3)
(int) 100
cpp-repl> calc.double_it(3)
(int) 8
cpp-repl> add(3)
(int) 4
cpp-repl> %restore add(int x) in Calc::inc(int n)
```

The filter affects every direct call to that target in the selected caller,
including callers compiled earlier. Calls through another helper, a function
pointer, or virtual dispatch are not selected. A caller without a supported
direct call is rejected. Use a non-virtual explicit call if a virtual method
needs caller filtering.
Private and protected methods can be selected as targets or callers. Native
addresses are resolved through the JIT using mangled symbol names. Deferred
session definitions are emitted through Clang's AST code-generation API, with
no generated `&Class::method` expression or change to access checking.
Ordinary REPL input and hook bodies still follow normal C++ access rules.

Each caller/target pair has its own pre, mock and post set. While that set is
active, it takes precedence over the target's global set and uses the original
target body when its own mock is absent. Other callers continue through the
global set, or the original body if no global hooks exist. Clearing the scoped
set restores this fallback. `%hooks` includes the `in` filter and C++ body.
`%restore <target> in <caller>` clears one pair; `%restore <target>` clears its
global set and every caller-specific set; bare `%restore` clears the session.

On macOS ARM64 and Linux x86_64, the same caller filter also supports two functions in a
precompiled library, including private methods. Load the existing library and
its declarations, then select the native caller normally:

```text
%lib ./libpoints.dylib
#include "point.hpp"
#include <iostream>
%pre add(int a, int b) in Point::inc(int) cpp`std::cout << "pre" << std::endl;`
%mock add(int a, int b) in Point::inc(int) cpp`return a+b+100;`
%post add(int, int) in Point::inc(int) cpp`result += 10;`
%restore add(int, int) in Point::inc(int)
```

On Linux, load `./libpoints.so` instead; the hook commands are identical.

This redirects only native call/tail-call instructions inside `Point::inc` that
target `add`. Native calls from `double_it` keep
their original behavior. `%restore` reinstates the original instructions;
session destruction restores any remaining patches. No library source or
on-disk binary is changed or rebuilt. Both addresses must be resolvable, the
process must permit code patching. macOS uses Mach-O function-start metadata
and supports ARM64 `B`/`BL` plus standard `ADRP`/`LDR`/`BR` linker stubs.
Linux requires glibc, ELF function sizes and section metadata. It decodes x86_64
instruction boundaries and handles relative `CALL`/`JMP`, normal/CET PLT entries,
and RIP-relative GOT calls such as `-fno-plt` output. Each matched instruction
must have at least five bytes; short or conditional branches to the target
are rejected before any changes. Inlined calls, dynamic indirect/virtual calls
and unrecognized stubs are unsupported. ELF libraries are bound eagerly so
their PLT/GOT destinations can be matched before the first call.
Apply changes while the affected native code is idle.
Callers whose entry address is shared by multiple exported symbols are rejected.
Native caller filters use their own hook set; global library hooks continue
to affect JIT-generated calls only.

Native hooks use Clang/LLVM and native OS APIs, with no additional instrumentation
dependency. LLVM decodes Linux x86_64 instructions; LLVM Object reads binary
metadata. Branch islands use `mmap`/`mprotect`. Linux updates private code through
`/proc/self/mem`, preserving executable-page permissions even with execmod
restrictions; macOS uses Mach copy-on-write protection APIs and restores the
original page permissions.
Configure with
`-DREPLXX_NATIVE_CALL_PATCHES=OFF` to disable this backend. Other platforms keep
support for caller filtering within JIT-generated code. 32-bit Linux x86 is not
supported by the native backend.

For instance methods, use `self->member` or `this->member` to access public
members; bare member names are not brought into scope. `self` has the method's
const/volatile qualification. Hooks affect all instances of the selected
method. `self`, `result` and names starting with `__cpp_repl_` are reserved.

```text
cpp-repl> struct Counter { int n; int get() const { return n; } };
cpp-repl> %mock int Counter::get() const cpp`return this->n + 100;`
cpp-repl> Counter{2}.get()
(int) 102
```

Targets can have a body compiled in this session, including `%add`-ed files, or
an exported symbol in a loaded library. For a library, load it with `%lib` and
include its header (or declare the function) before selecting its signature.
Global hooks redirect calls and function pointers generated by the REPL,
including earlier JIT callers. Calls inside a library keep their native
destinations unless selected by a supported native caller filter as described
above. Function pointers returned by native code are not redirected. Symbols
absent from the library's exports cannot be looked up.
Unresolved declarations, templates, constexpr functions, variadic functions,
constructors/destructors and operator-name signatures are unsupported.
Parameters passed by value must be trivially
copyable; use references for types such as `std::string`. Hook code has the
session's global scope and accesses members using ordinary C++ access rules.

- **Highlighting** (`src/cpp_lexer.*`, `src/highlight_cpp.*`): keywords, built-in
  and std types, strings/chars with escapes (including raw strings), numbers
  (hex, binary, float, `'` separators, suffixes), comments, preprocessor lines,
  operators, and brackets colored by nesting depth (unmatched ones in red).
  `%` lines are colored by the command grammar: command names bright green,
  paths bright blue, `:` separators yellow, and the first grammar error (an
  unknown command, a dangling `:`, extra arguments...) bright red. Works across
  embedded newlines. Embedded Clang analysis overlays semantic identifier
  colors: types bright cyan, namespaces bright blue, functions bright green,
  methods green, fields cyan, parameters yellow, variables light gray, and enum
  constants bright magenta. The overlay resolves the current edited buffer
  against session declarations without executing it. Strings, comments, command
  operands and shell blocks keep their existing colors. Unresolved or incomplete
  constructs retain lexical coloring; buffers larger than 64 KiB use lexical
  coloring alone. Repaints reuse results until the buffer, session or flags change.
  Analysis runs on a background thread (`src/editor_background.*`), so typing
  never waits for it: after a pause the editor asks for the semantic colors and
  call signatures of the current text, shows lexical colors until they arrive,
  and repaints when they do. A key press drops the request in flight. The worker
  only reads the session while the prompt is idle; Tab and Enter stop it first,
  and the line is never executed while it runs. Tab on a large namespace imports
  only the declarations that start with what was typed.
- **Errors while typing**: after the same pause, the first error in the line is
  underlined in red and its message appears after the line in gray (for example
  `error: use of undeclared identifier 'total'`). Unfinished input is not flagged:
  nothing at the last typed token or after it, nothing inside a call whose
  arguments the cursor is in, and no error that only exists because a later
  input may redefine what the session holds (redefinitions and the ambiguity
  between the old and new declaration). The mark follows edits made before it or
  after its statement, and goes away as soon as the statement it is in is edited,
  until the next analysis decides. It is not shown when a declaration the
  analysis needs could not be imported, and it never reaches the submitted line
  or the history.
- **Multiline**: Enter is bound to a handler that inserts a newline in the same
  buffer while the input is incomplete (open `() [] {}`, unterminated
  string/char/raw string, open `/*`, trailing `\` in a `#` line, or a line
  ending in an operator or comma) and submits otherwise. The block stays
  editable and becomes one history entry. Blank lines continue an incomplete
  block; Ctrl+C cancels it. Ctrl+J always inserts a newline.
- **Completion** (Tab): embedded Clang semantic completion in a disposable
  compiler importing the session's current declarations; no LSP is required.
  Tab extends the common name prefix; another Tab lists colored suggestions
  with parameter names, return/data types and kind labels. Overloads appear as
  separate rows. Tab on an overloaded name or an unselected empty call opens
  a signature menu; Up/Down selects a row and Tab accepts it. The chosen
  signature supplies the gray parameter hints and argument stops. Escape closes
  the menu, and ordinary editing dismisses it. Selection guides the editor;
  C++ still resolves the call from the argument types.
  Completing a function or method inserts `()` and leaves the
  cursor at the first argument. Light-gray hints inside the parentheses show
  parameter names, blank argument slots and types, with the return type after `)`.
  Type an argument and press Tab to move to the next slot; Shift+Tab returns
  to the previous slot, and Tab after the last argument moves past `)`.
  These hints are display-only: they never enter executed C++ or history.
  Enter keeps the annotations on a completed call's terminal line by default,
  including when the cursor has moved past `)` or `;`. Parameter names and types
  also remain on calls inside expressions, such as `add(1, 2) + 20`; a return
  annotation appears only when no expression code follows that call.
  Required empty arguments keep the call editable on Enter; default arguments
  may be omitted. Ordinary comma-separated typing also works. Existing call
  parentheses are reused, and completing in the middle of a name replaces its
  remaining characters. Suggestions
  follow Clang's context/type priorities and omit inaccessible or unavailable
  members. Completion handles locals in unfinished multiline input, inheritance,
  `const` receivers, namespaces and member access after calls. While entering a
  function call, the same inline parameter hints appear after a short pause.
  After `#`, suggestions follow Clang's preprocessor context: directive keywords,
  macro operands or conditional-expression macros, rather than unrelated C++
  symbols. Unique prefixes such as `#def` complete immediately; `#i` has several
  valid matches, including `if` and `include`.
  Header-name completion uses Clang's configured include search paths, including
  quoted, angle-bracket and nested paths.
  Tab also completes `%` commands, filesystem paths after `%lib `,
  `%add-path `, `%add ` and `%reload `, and class names after `%class `,
  `%methods ` and `%fields `. The member commands also complete their option
  keywords, access values and parent traversal booleans.
  Symbol operands of `%info`, `%type` and `%define`, and the record
  operands above, use Clang semantic completion instead of walking the full
  session symbol list. Complete a namespace (offered with `::`), then its
  members, for example `%info project::Wid<Tab>`. Command operands insert
  qualified declaration names without call parentheses. Record operands
  include record aliases, and inspection operands can complete private members.
  Command operands preserve the original user-header selection policy: declarations
  in system headers, as classified by Clang for the active toolchain (including
  paths configured with `-isystem`), are excluded even for explicitly qualified
  names. Ordinary C++ completion is unaffected.
  Candidate names are filtered before formatting signatures or documentation.
  Unqualified completion's fallback uses a cached prefix index of Clang
  identifiers, then checks matching names through Clang's scope lookup; it does
  not enumerate all session symbols on each Tab.
  This uses the existing session AST and header PCH cache; no clangd process or
  separate project index is needed. Symbols in files not loaded into the session
  are not offered.
  The pinned replxx dependency carries local completion and display extensions;
  `cmake/replxx-display.patch` preserves its existing insertion and pagination
  behavior. `scripts/editor-grounding.ctk` traces the AST analysis and rendering
  paths using this build's compilation database.
- **Paired delimiters**: typing `(`, `[`, `{`, `"` or `'` closes the pair and keeps
  the cursor inside. Typing an existing closer moves past it; Backspace between
  an empty pair removes both characters. Include directives also pair `<` with
  `>`; ordinary C++ angle brackets retain normal typing. Quotes, escapes, comments,
  raw strings and numeric separators keep their C++ meaning. Pairing applies to C++ input
  and embedded C++ command bodies; shell and path operands retain normal typing.
- **Syntax colors**: keywords, types, literals, comments, operators and
  brackets (by depth) are colored as you type. `[[attribute]]` names, the
  directive, include path and macro name of a `#` line, and user-defined
  literal suffixes (`"text"s`, `5_km`) each have their own color. Keywords follow
  the session's language standard: `concept`, `requires`, `consteval`, `constinit`
  and `co_await`/`co_return`/`co_yield` are keywords only from C++20, so start
  with `-std=c++20` to see them; `final` and `override` are keywords only where
  they are specifiers. The bracket next to the cursor and its partner are
  underlined and bold; brackets inside strings and comments are ignored.
- **Auto-indent**: Enter inside an unfinished block indents the new line two
  spaces per open bracket. Enter between the pair the editor inserted for `{`
  opens it (`{`, an indented empty line, `}`), and typing `}` closes that block
  and lines it up. Text pasted without bracketed-paste support arrives as one
  burst and keeps its own indentation. Commands, their `cpp` ` and shell blocks,
  and the inside of string literals, raw strings and comments are never indented.
  Enter on an unfinished block still continues while only the block's `}`
  follows the cursor; move to the last line (Down, then End) to submit it
  without typing `}`.
- Semantic colors and parameter hints appear after a short pause in typing
  (`%set hint_delay`); lexical colors remain immediate and Tab completion runs on demand. Function
  addresses and `using` declarations complete names without inserting a call.
- Before the interactive prompt, the editor caches the initial sequence of
  successful preprocessor-only inputs (such as startup `#include` directives)
  as a precompiled header. Later session declarations are imported on demand,
  and parameter hints request signatures without enumerating all symbols.
  The cache lives in `$XDG_CACHE_HOME/cpp-repl/editor-pch`, or
  `~/.cache/cpp-repl/editor-pch` when `XDG_CACHE_HOME` is unset. Compiler settings,
  working directory and header contents identify the cache. If a captured header
  changes during a session or Clang rejects the cache, the editor falls back to
  importing the existing session declarations. Headers typed at the prompt after
  startup are not part of the cache, so each analysis imports the declarations it
  touches (a few hundred milliseconds for standard headers); the worker thread
  keeps that off the typing path.
  The manifest next to each cached PCH records the size, inode and modification
  and change times of the PCH and of every header it depends on. After one start
  has proved the contents by hash, later starts trust an unchanged stamp
  instead of reading and hashing the files; the first start after a build, or
  after a file changed within two seconds, still hashes. Cached files are kept
  within 1 GiB and 30 days of use (the PCH of the current start and anything used
  in the last ten minutes are never removed). Set `CPP_REPL_PCH_CACHE_MAX_MB` or
  `CPP_REPL_PCH_CACHE_MAX_AGE_DAYS` to change these limits; `0` disables one.
- Ctrl+L clears the screen; Ctrl+D (or `%quit`) exits.
  If the output pipe closes (`cpp-repl | head`), the session stops after the
  current input instead of being killed by `SIGPIPE`.
- Line history persists between sessions, only when input is a terminal (a piped
  run neither reads nor writes it). It is `.cpp-repl/history` in the nearest
  project `.cpp-repl` directory (not `~/.cpp-repl`), otherwise `history` under
  `$XDG_STATE_HOME/cpp-repl/` (default `~/.local/state/cpp-repl/`). Add
  `.cpp-repl/history` to the project's ignore file. The size is 1000 lines unless
  `--history-size <n>` or `CPP_REPL_HISTORY_SIZE` says otherwise (0 keeps none);
  `%set history_size = <n>` changes it for the running session.
  History written by earlier versions as `./.replxx_history` is read once, when
  the new file does not exist yet, and is never written or deleted. Ctrl+L
  clears the screen; Ctrl+D (or `%quit`) exits.

### Session record, restore and control

`%help` lists the commands by topic within 80 columns; `%help <command>` shows
the grammar, a description and an example. A mistyped command or `%set` key
suggests the nearest name (`%hlep` offers `%help`).

Every input accepted at the prompt is recorded in the session. `%history [n|all]`
lists the last n (default 20), and `%save <file.repl> [--force]` writes them as a
script that `%source` or `cpp-repl file.repl` replays. Failed inputs, queries
(`%class`, `%info`, `%libs`, ...) and the session commands themselves are not
recorded; `! shell` lines are listed but never written to a saved script or
replayed. A command with ``shell`` substitutions is recorded as the text that ran,
so replays do not run the shell again. `%time <input>` runs C++ and prints the
elapsed wall time, compilation included; it is recorded as the plain input.
`%vars` lists the variables that user code defined, with their types.

In a terminal session each input is also appended to
`$XDG_STATE_HOME/cpp-repl/sessions/<directory>/current.journal` before it runs,
and marked finished afterwards. If the process dies (a crash, a closed terminal,
`kill`), the next start in the same directory says so and offers
`%restore-session` (or start with `cpp-repl --restore` to replay before the first
prompt). A clean exit with `%quit` or Ctrl+D removes the journal. Restore replays
the finished, successful inputs through the same path as the prompt, skips the
input that was running when the session ended (and says which), reports inputs
that had failed, stops at the first replayed input that fails, and journals the
replayed inputs again. Replay differs from the original when: a file given to
`%add`, `%source`, `%reload` or `%lib` changed since it was recorded (a warning
names it); the C++ read the environment, time, random numbers or files; an input
that failed originally had a partial effect; `! shell` lines are skipped; or the
output of a `` `shell` `` substitution contained a pair of backticks. Records are
written to the file before the input runs, so they survive the process dying but
are not synced to disk, and a second cpp-repl in the same directory runs without
a journal. The journal also survives `exit(0)` called from C++, which cpp-repl
cannot tell from a crash.

`%undo [n]` removes the last n accepted C++ inputs without restarting. It
refuses, with the reason, whenever the input could leave something behind:
statements and expressions (their effects cannot be taken back), preprocessor
directives, commands, definitions that replaced or overloaded an earlier name,
initializers that run code, variables with destructors (these would run at exit
on freed code), and active hooks. It is meant for a function, class or plain
variable defined by mistake. `%reset` restarts cpp-repl with an empty session
(the process runs itself again with its original arguments, without `--restore`;
terminal sessions only). It is the general way back; startup scripts and `-e`
inputs run again.

`cpp-repl --json` runs the script, the `-e` inputs, or else the inputs piped to
stdin (split like `%source` does: a line continues while a C++ or command block is
open) and prints one JSON object per line instead of the normal output:

```text
{"index":2,"input":"x * 7","ok":true,"stdout":"(int) 42\n","stderr":"","ms":7.58}
```

`stdout` and `stderr` hold what that input alone printed, including the value
display, program output and compiler diagnostics. A failed input does not stop the
run; the exit status is 1 if any failed. When startup scripts exist, one
`{"event":"startup",...}` object comes first. An input left open (for example
`int f(`) swallows the lines after it and is reported as incomplete at the end of
the stream; with `-e`, every input stands alone.

### Long listings and the pager

At the prompt, the output of a listing or inspection command that is longer
than the terminal is shown through a pager: `$PAGER`, or `less -FRX` when it
is not set (colours are kept and the text stays on screen after you quit). The
height and width are read from the terminal when the command runs, and wrapped
lines count. It applies to `%help`, `%class`, `%methods`, `%fields`, `%info`,
`%syminfo`, `%type`, `%asm`, `%ir`, `%ast`, `%symbols`, `%hooks`, `%history`,
`%vars`, `%libs`, `%libinfo` and `%compile-opts`. It never applies to
error messages (a command that fails prints as usual), to values or to the
output of the C++ you run, to commands that act or print progress (`%add`,
`%lib`, `%reload`, `%define`, `%time`, `!` and the rest), to `%source` and
startup scripts, to `-e` inputs, `--json`, or a run whose input or output is
not a terminal. An empty `$PAGER`, a pager that cannot be found, `TERM=dumb` or
a terminal of unknown size give plain output without a message. Ctrl+C is
left to the pager while it runs, and quitting it early (`q`) is not an error.
`%set pager = off` turns paging off.

### Session options

Use `%set <option> = <value>` to change an option and `$option` to show its
current value. Tab completes option names and values. Unknown options
and invalid assignments report an error without changing session settings.

| Option | Default | Behavior |
| --- | --- | --- |
| `print_values` | `true` | Print non-void expression values, including calls and assignments ending in `;`; `false` mutes automatic result output. |
| `keep_hints` | `true` | Retain gray call annotations after Enter; `false` removes them from the submitted line while keeping editing hints. |
| `theme` | `dark` (`none` with `NO_COLOR` or a non-terminal stdout) | `dark`, `light` or `none`; see [Colors and themes](#colors-and-themes). |
| `hint_delay` | `160` | Milliseconds of quiet before semantic colors and parameter hints appear, `0` to `5000`. `0` analyzes on every keystroke. |
| `print_depth` | `3` | Nesting levels of a printed value before an aggregate shows `{...}` (1 to 100000). |
| `print_elements` | `100` | Elements shown of an array or container before `… +N more` (1 to 100000). |
| `pager` | `auto` | `auto` shows a listing longer than the screen through the pager (see [Long listings](#long-listings-and-the-pager)); `off` prints everything directly. |
| `history_size` | `1000` (or `--history-size`) | Lines of line history, `0` to `999999999`; the same limits as `--history-size`. Applies to the live history at once; a smaller size drops the oldest lines, and `0` keeps none (the history file is then left unwritten). A session started with `--history-size 0` never writes the file, whatever is set later. |

```text
cpp-repl> int add(int a, int b) { return a + b; }
cpp-repl> add(10, 20);
(int) 30
cpp-repl> %set print_values = false
print_values = false
cpp-repl> $print_values
print_values = false
cpp-repl> %set keep_hints = false
keep_hints = false
```

Expressions execute once in either output mode. Declarations, void expressions
and control flow have no synthetic result; explicit program output is unaffected.
Semicolon expressions requiring temporary-object cleanup execute with ordinary
C++ lifetimes and may omit automatic value output: Clang's value-capture rewrite
can lose those cleanups. This includes class results with nontrivial destructors.
When one input contains several expressions, Clang's last captured value is shown.
A semicolon expression whose result is a standard stream (`std::cout << x;`,
`std::cin >> x;`, `out << x;`) has no automatic output either: the stream is
returned only so the next operator can chain. Leave the `;` off to print the
stream object itself.
Options apply immediately within the session. Put `%set` commands in startup
`.repl` files to reuse your preferences in later sessions; `$option` is a standalone
query, rather than substitution inside C++ source.

### Printing values

A value is printed by its type, reading the object's memory; no user code runs for
arrays, structs, enums and pointers.

```text
cpp-repl> struct P { int x; double y; std::string name; }; P p{1, 2.5, "pt"};
cpp-repl> p
(P) {x = 1, y = 2.5, name = "pt"}
cpp-repl> int grid[2][2] = {{1, 2}, {3, 4}};
cpp-repl> grid
(int[2][2]) {{1, 2}, {3, 4}}
cpp-repl> std::map<std::string, std::vector<int>> m{{"a", {1, 2}}};
cpp-repl> m
(std::map<std::basic_string<char>, std::vector<int>>) {"a": {1, 2}}
cpp-repl> wchar_t w = L'a';
cpp-repl> w
(wchar_t) 97 L'a'
```

Characters show their code and literal, enums their enumerator, `__int128`,
`_Float16`, `__float128`, `_BitInt` and complex values their number. `std::string`,
`string_view`, `vector`, `array`, `deque`, `list`, `forward_list`, `set`, `map`, their
`multi`/`unordered` forms, `pair`, `tuple`, `optional`, `variant`, smart pointers,
`bitset`, `complex` and similar standard types print their contents. The first
print of a given standard type compiles a small helper into the session (about
15 ms); later prints reuse it. A helper that faults on a damaged container prints
`<fault while printing>` instead of ending the session. Output is bounded by
`print_depth`, `print_elements` and a total length of 4000 characters. User-defined
containers print as their fields; `operator<<` is not called.

### Colors and themes

`%set theme = dark|light|none` recolors everything cpp-repl draws: the prompt,
syntax and semantic colors, `%command` grammar, hints and the selection menu,
and `%info`-style output. `dark` is the original 16-color palette. `light` uses
fixed xterm 256-color entries, each at least 4.5:1 contrast against a white
background (the unit tests compute this), so it does not depend on the terminal's
own color scheme. `none` produces no color escapes: ghost text and hints are
shown dim, the selected menu row and the matching bracket are bold or underlined.

The starting theme is `none` when `NO_COLOR` is set to a non-empty value, when
`TERM=dumb`, or when stdout is not a terminal; otherwise `dark`. `NO_COLOR` also
turns off Clang's colored diagnostics. An explicit `%set theme = dark` overrides
`NO_COLOR`. Put the `%set` in a startup `.repl` file to keep a preference; nothing
is persisted.

Non-interactive smoke test (ordinary C++ is read line by line; hook blocks
can span multiple lines):

```sh
printf 'int n = 6;\nn * 7\n%%quit\n' | ./build/cpp-repl
```

### Faults in executed code

A fault in the code you run does not end the session. An uncaught C++ exception
prints `error: uncaught exception: <what()>`; SIGSEGV, SIGBUS, SIGFPE, SIGILL,
SIGTRAP and SIGABRT (including stack overflow, `abort()` and failed `assert`s) print
`error: execution stopped by signal N (...)`. The input is dropped, except that
an input that threw keeps what it ran up to the throw (a variable defined before
the `throw` stays). A signal skips destructors and can leave a lock held, so the
message says the session state may be inconsistent.

- Ctrl+C while code is running stops it and returns to the prompt. At the prompt
  it still cancels the line.
- The guard covers the input's execution, value printing and destruction, hook
  and mock bodies, `%source` and startup scripts, static initializers of `%add`ed
  files, and `%lib` constructors. A fault on a thread your code created, or
  while no input is running, still ends the process.
- `exit(n)`, `_exit(n)` and `_Exit(n)` called by your code save the history and
  end the session with status `n`. At `%quit` and EOF the history is saved first,
  then the session's objects are destroyed under the guard; a fault there (an
  unjoined `std::thread` object, for instance) is reported and the process ends.
- A crash inside Clang while parsing, or an LLVM fatal error, drops that input and
  marks the session degraded: Clang's state may be damaged, so the first such
  report says so, and the process exits without teardown (the history is saved).
  Input nested more than 512 brackets deep is refused before parsing.
- A control statement whose last statement has no `;` (`if (x) y`, `while (x) y`,
  `for (...) y`, `do y; while (x)`) gets the `;` added. Clang itself crashes on these.
- `return` inside a top-level `{ }`, `if`, `for`, `while`, `switch`, `do` or `try`
  is refused: the interpreter ignores it, so `for (;;) { return; }` would never
  end. `return` inside a lambda, function or class body is fine.
- `%try <C++ code>` runs one line of C++ in a forked child. A crash, an endless loop
  (Ctrl+C or a 60 second limit stops it) and every change the code makes stay in the
  child; the result prints as usual. Use it for code you expect to be dangerous.
- Invalid inline assembly is reported as an error and the input is dropped.
- `thread_local` variables work across inputs. Their destructors run when the
  session ends.

## Agent skill

The [cpp-repl skill](skills/cpp-repl/SKILL.md) guides Codex and Claude through
reproducing C++ behavior, inspecting symbols and libraries, testing hooks, and
debugging the REPL itself. Install the complete folder so its references remain
available:

```sh
mkdir -p ~/.codex/skills ~/.claude/skills
cp -R skills/cpp-repl ~/.codex/skills/
cp -R skills/cpp-repl ~/.claude/skills/
```

Invoke it with `$cpp-repl` in Codex or `/cpp-repl` in Claude Code; matching tasks
can also select it automatically.

## Layout

- `src/main.cpp` - creates the interpreter, input loop, history, Ctrl+C/D
- `src/execution_guard.cpp` - signal, exception and LLVM fatal-error guard around
  parsing and execution, exit interception, session shutdown
- `src/input_preparation.cpp` - trailing-statement completion, `return` and
  nesting-depth checks applied before parsing
- `src/cpp_interpreter.cpp` - `clang::Interpreter` wrapper: platform flags
  (resource dir, libc++, SDK), execution, value printing, symbol check,
  `%lib` hand-over to the JIT, code completion
- `src/value_format.cpp`, `src/value_capture.cpp` - value printing by AST type,
  helpers for standard containers, and the capture of values Clang cannot hold
- `src/cpp_inspect.cpp` - AST queries: user classes, `%class` synopsis,
  `%methods` / `%fields` member lists and
  layout, member names for completion
- `src/project_compilation_database.cpp` - startup database discovery and
  Clang Tooling compile-command selection and adjustment
- `src/source_compile_options.cpp` - scoped per-file frontend options,
  include search paths and macro restoration
- `src/startup_files.cpp` - user scripts, then nearest-project numbered `.repl` scripts
- `src/cpp_symbols.cpp` - `%info` symbol metadata, overload lookup and aligned output
- `src/function_hooks.cpp` - overload lookup, per-function JIT routing,
  mock and hook compilation
- `src/repl.cpp` - replxx callbacks, key bindings, command execution
- `src/cpp_lexer.cpp` - C++ lexer, incompleteness check, member-access
  detection for completion
- `src/highlight_cpp.cpp` - token to color mapping
- `src/commands.cpp` - `%` command table, parsing, dispatch, path completion
- `src/library_manager.cpp` - `%add-path` search paths and `%lib` dlopen
  handles; a load hook registers each library with the interpreter
- `src/highlight_repl.cpp` - picks command vs. C++ highlighting
- `tests/cpp_lexer_test.cpp`, `tests/commands_test.cpp`,
  `tests/cpp_interpreter_test.cpp` - googletest unit tests;
  `tests/pty_smoke.py` - pty test
