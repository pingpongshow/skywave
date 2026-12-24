#pragma once
// Small differences between POSIX and Windows that several files share.
#include <cstdlib>
#include <ctime>
#include <string>

namespace skw {

inline std::tm localTime(std::time_t t) {
  std::tm tm{};
#ifdef _WIN32
  localtime_s(&tm, &t);
#else
  localtime_r(&t, &tm);
#endif
  return tm;
}

// The user's home directory; empty if unknown.
inline std::string homeDir() {
  const char* h = std::getenv("HOME");
#ifdef _WIN32
  if (!h || !*h) h = std::getenv("USERPROFILE");
#endif
  return h ? h : "";
}

inline void setEnv(const char* name, const char* value) {
#ifdef _WIN32
  _putenv_s(name, value);  // an empty value removes the variable
#else
  ::setenv(name, value, 1);
#endif
}
inline void unsetEnv(const char* name) {
#ifdef _WIN32
  _putenv_s(name, "");
#else
  ::unsetenv(name);
#endif
}

}  // namespace skw
