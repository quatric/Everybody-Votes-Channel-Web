// Real Wii Remotes can't be reached from a page; remotes are simulated (remote_link.h).
#include "remote_link.h"

void link_backend_start(int mode)
{
    (void)mode;
}
void link_backend_search(void) {}
void link_backend_handover(void) {}
