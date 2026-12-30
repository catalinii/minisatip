#ifndef API_VARIABLES_H
#define API_VARIABLES_H

#include <string>
#include <string_view>

std::string render_satip_xml(std::string_view xml);
int escape_json_string(char *dest, int dl, char *src, int sl);

#endif
