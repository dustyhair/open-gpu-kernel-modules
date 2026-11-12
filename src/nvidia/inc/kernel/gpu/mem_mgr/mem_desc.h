
#include "g_mem_desc_nvoc.h"

NV_STATUS memdescUnmapIommuChecked(PMEMORY_DESCRIPTOR pMemDesc,
                                  NvU32 iovaspaceId);
NV_STATUS memdescUnmapIommuDupChecked(PMEMORY_DESCRIPTOR pMemDesc,
                                     NvU32 iovaspaceId);
#if defined(NV_SUNOS)
NV_STATUS memReleaseTrackedOsDescGuardsChecked(PMEMORY_DESCRIPTOR pMemDesc,
                                               NvU32 retainedMemoryRefs);
#endif


#if defined(NV_SUNOS)
NV_STATUS memdescFreeSysmemChecked(PMEMORY_DESCRIPTOR, NvBool);
NV_STATUS osFreePagesChecked(PMEMORY_DESCRIPTOR);
NV_STATUS osFreePagesCheck(PMEMORY_DESCRIPTOR, NvU32);
NV_STATUS osFreePagesBegin(PMEMORY_DESCRIPTOR, NvU32);
#endif

#if defined(NV_SUNOS)
NV_STATUS memdescReleaseBootRootChecked(PMEMORY_DESCRIPTOR *);
NV_STATUS osHandoffRetiredBootPages(PMEMORY_DESCRIPTOR, void **);
#endif

#if defined(NV_SUNOS)
NV_STATUS memdescFreeUnpublishedSysmemChecked(MEMORY_DESCRIPTOR *, NvBool);
#endif
