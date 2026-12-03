/* AME-internal parser names, not an installed/public API.
 * Include this instead of the vendor header, to prevent global symbol clashes
 * with applications that use tomlc17 or a different TOML library themselves.
 * Do not change global parser options while results exist or parses run. */
#ifndef AME_TOML_PRIVATE_H
#define AME_TOML_PRIVATE_H
#define DATUM_ZERO ame_private_toml_datum_zero
#define toml_parse ame_private_toml_parse
#define toml_parse_named ame_private_toml_parse_named
#define toml_parse_file ame_private_toml_parse_file
#define toml_parse_file_named ame_private_toml_parse_file_named
#define toml_parse_file_ex ame_private_toml_parse_file_ex
#define toml_free ame_private_toml_free
#define toml_get ame_private_toml_get
#define toml_seek ame_private_toml_seek
#define toml_merge ame_private_toml_merge
#define toml_equiv ame_private_toml_equiv
#define toml_default_option ame_private_toml_default_option
#define toml_set_option ame_private_toml_set_option
#include "../../external/tomlc17/tomlc17.h"
#endif
