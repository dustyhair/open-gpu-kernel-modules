
#include "g_mem_nvoc.h"


#if defined(NV_SUNOS)
NV_STATUS memPrepareSysmemFreeChecked(RsResourceRef *, NvBool);
#endif

#if defined(NV_SUNOS)
NV_STATUS memBeginSysmemLifetimeChecked(Memory *);
NvBool memHasSysmemLifetimeChecked(Memory *);
void memTrackSysmemDescriptorChecked(Memory *, MEMORY_DESCRIPTOR *);
void memPublishSysmemLifetimeChecked(Memory *);
NV_STATUS memAbortSysmemCtorChecked(Memory *, MEMORY_DESCRIPTOR *);
NV_STATUS memRetrySysmemOwnersChecked(OBJGPU *, NvBool);
NV_STATUS memCheckSysmemDeviceEmptyChecked(OBJGPU *);
NV_STATUS memCheckSysmemHandleChecked(NvHandle, NvHandle, NvBool);
NV_STATUS memCheckSysmemClientFreeChecked(NvHandle);
NV_STATUS memCheckSysmemAncestorFreeChecked(NvHandle, NvHandle);
NV_STATUS memCheckSysmemUseChecked(RsResourceRef *);
NV_STATUS memAdmitSysmemCpuUnmapChecked(RsResourceRef *, RsCpuMapping *, NvBool *);
NV_STATUS memCommitSysmemFreeAfterTlsChecked(RsResourceRef *);
void memCommitSysmemResourceChecked(RsResourceRef *);
NV_STATUS memAbortSysmemResourceChecked(RsResourceRef *, NvBool *);
NV_STATUS memDestructCommonWithDeviceChecked(Memory *);
NV_STATUS memValidateLocalFbWrapperChildChecked(Memory *, Memory *);
NV_STATUS memValidateLocalFbWrapperRollbackChecked(Memory *, Memory *);
NV_STATUS memDetachLocalFbWrapperChecked(Memory *, NvBool);
#endif

#if defined(NV_SUNOS)
void memCompleteNoDeviceDestroyChecked(Memory *);
#endif

#if defined(NV_SUNOS)
NV_STATUS memDetachFbMetadataChecked(Memory *);
#endif
