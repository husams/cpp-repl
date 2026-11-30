#pragma once

namespace clang {
class FunctionDecl;
class Sema;
}  // namespace clang

namespace example {

// True when `function` is known not to throw. An implicit or defaulted special
// member (a declared-only destructor, a defaulted operator=) and a member of an
// instantiated template carry an exception specification that Clang has not
// computed yet, and asking such a type whether it can throw is undefined
// behaviour. With `sema` the specification is resolved first; without it an
// unresolved one counts as potentially throwing.
bool is_nothrow(clang::Sema* sema, const clang::FunctionDecl& function);

}  // namespace example
