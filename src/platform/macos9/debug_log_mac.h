/* Live debug log streamer for Mac OS 9 -> host PC Python receiver. */
#ifndef AURA_MACOS9_DEBUG_LOG_MAC_H
#define AURA_MACOS9_DEBUG_LOG_MAC_H

#include <stdbool.h>
#include <stddef.h>

void mac_debug_log_init(void);
void mac_debug_log_idle(void);
bool mac_debug_log_busy(void);
void mac_debug_log_quit(void);

#endif
