
#include "g_os_nvoc.h"

/* Fail-closed unmap for RM OS-descriptor imports. */
NV_STATUS osIovaUnmapChecked(PIOVAMAPPING pIovaMapping);


#if defined(NV_SUNOS)
NV_STATUS osPrepareGpuShutdownChecked(OBJGPU *);
NvBool osGpuTerminalShutdownComplete(OBJGPU *);
NvBool osGpuShutdownIsPrepared(OBJGPU *);
void osGpuRecordBootstrapAttempt(OBJGPU *);
void osGpuRecordTerminalShutdown(OBJGPU *);
#endif
