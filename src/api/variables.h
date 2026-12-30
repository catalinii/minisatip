#ifndef API_VARIABLES_H
#define API_VARIABLES_H

#include <string>

inline constexpr int JSON_BANDWIDTH_MAXLEN = 1024;

int var_eval(const char *orig, int len, char *dest, int max_len);
int is_var(const char *s);
int escape_json_string(char *dest, int dl, char *src, int sl);
std::string get_json_state();
int get_json_bandwidth(char *buf, int len);

#endif
