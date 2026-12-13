# Floating-point std::from_chars is C++17 but arrived late in some standard libraries
# (libstdc++ 11, libc++ 20). The parser (M2) uses it when available and falls back to strtod.
include(CheckCXXSourceCompiles)
set(CMAKE_REQUIRED_FLAGS "-std=c++17")
check_cxx_source_compiles("
  #include <charconv>
  int main() {
    const char s[] = \"1.5\";
    double v = 0.0;
    auto r = std::from_chars(s, s + 3, v);
    return r.ec == std::errc{} ? 0 : 1;
  }" MDA_HAVE_FLOAT_FROM_CHARS)
unset(CMAKE_REQUIRED_FLAGS)
