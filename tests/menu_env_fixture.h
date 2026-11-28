/* Stand-ins for the separate Environment Flags file in graphics and controls fixtures. */
#include <cstdlib>
#ifndef _WIN32
#include <unistd.h>
#else
#define GetCurrentProcessId fixture_env_process_id
inline unsigned fixture_env_process_id() { return 1; }
#endif
struct FixtureEnvPath { bool empty() const { return true; } };
struct FixtureEnvChoice { const char* value; };
struct FixtureEnvSpec { const char* key; const FixtureEnvChoice* choices; };
inline FixtureEnvPath env_flag_path;
inline FixtureEnvSpec env_specs[1];
inline int env_flag_choice[1];
inline const char* env_flag_status;
namespace env_flags_menu {
inline bool save(const FixtureEnvPath&, const char*, const char*, unsigned) { std::abort(); }
}
