#ifndef AION_MODS_PING
#define AION_MODS_PING

/// Round trip time in milliseconds for display, or -1 while there is nothing to show.
int GetDisplayedPing();

/// The median of the last few round trips in milliseconds, or -1 before the first answer: how far [OthersPosition] leads other characters.
int GetLeadPingMs();

/// Whether the ping overlay is currently visible.
bool IsPingOverlayVisible();

#endif
