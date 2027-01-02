#ifndef MEGASAT_H
#define MEGASAT_H

#include "adapter.h"
#include "socketworks.h"
#include <stddef.h>

#ifndef DISABLE_MEGASAT
void find_megasat_adapter();
void megasat_setup_dvr(adapter *ad);
int megasat_is_tb100(int pa);
int megasat_dummy_read(int socket, void *buf, size_t len, void *ss, int *rv);
int megasat_read_dmx(sockets *s);
int megasat_close(adapter *ad);
size_t megasat_clamp_read_len(size_t len);
#endif

#endif
