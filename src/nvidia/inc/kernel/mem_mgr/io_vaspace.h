
#include "g_io_vaspace_nvoc.h"

/* Fail-closed release for a sole root mapping of an OS descriptor. */
NV_STATUS iovaspaceReleaseMappingChecked(OBJIOVASPACE *pIOVAS,
                                        PIOVAMAPPING pIovaMapping);


#if defined(NV_SUNOS)
NV_STATUS iovaspaceReleaseExclusiveSubmappingChecked(OBJIOVASPACE *, PIOVAMAPPING);
#endif
