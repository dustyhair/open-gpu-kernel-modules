
#include "g_video_mem_nvoc.h"


#if defined(NV_SUNOS)
NV_STATUS vidmemRegistrationBeginChecked(Memory *);
void vidmemRegistrationCompleteChecked(Memory *, NV_STATUS);
NV_STATUS vidmemPrepareFreeRetireChecked(RsResourceRef *, NvBool);
NV_STATUS vidmemCheckUseRetireChecked(RsResourceRef *);
NvBool vidmemRetirePendingChecked(void);
#endif
