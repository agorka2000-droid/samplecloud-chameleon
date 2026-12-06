// The exported CLAP entry point. make_clapfirst_plugins compiles this file once per plugin format.

#include "plugin_entry.h"

extern "C"
{
#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wattributes"
#endif

    CLAP_EXPORT const clap_plugin_entry clap_entry = {CLAP_VERSION_INIT, scp_entry_init, scp_entry_deinit, scp_entry_get_factory};

#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif
}
