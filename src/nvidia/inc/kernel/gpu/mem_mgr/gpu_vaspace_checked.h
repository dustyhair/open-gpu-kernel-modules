/*
 * SPDX-FileCopyrightText: Copyright 2026 Edgecast Cloud LLC.
 * SPDX-License-Identifier: MIT
 */

#ifndef _GPU_VASPACE_CHECKED_H_
#define _GPU_VASPACE_CHECKED_H_

#if defined(NV_SUNOS)
NV_STATUS gvaspaceAdmitLeafChecked(OBJGVASPACE *, OBJGPU *, NvU64, NvU64,
                                   NvU64);
NV_STATUS gvaspaceUnmapLeafChecked(OBJGVASPACE *, OBJGPU *, NvU64, NvU64,
                                   NvU64, NvBool *, NvBool *, NvBool *);
NV_STATUS gvaspaceInvalidateTlbChecked(OBJGVASPACE *, OBJGPU *,
                                       VAS_PTE_UPDATE_TYPE);
#endif

#endif
