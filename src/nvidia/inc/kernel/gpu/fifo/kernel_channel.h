
#include "g_kernel_channel_nvoc.h"


#if defined(NV_SUNOS)
NV_STATUS kchannelPrepareFreeRetireChecked(RsResourceRef *);
NV_STATUS kchannelAdmitVaRetireChecked(RsClient *, OBJGPU *, OBJVASPACE *);
NV_STATUS kchannelAdmitActiveVaUnmapChecked(RsClient *, OBJGPU *, OBJVASPACE *);
NV_STATUS kchannelCheckUseRetireChecked(RsResourceRef *);
NvBool kchannelRetirePendingChecked(void);
#endif
