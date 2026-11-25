/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0-only
\************************************************************/

#ifndef _FLUX_CORE_JOBSPEC1_CARBON_H
#define _FLUX_CORE_JOBSPEC1_CARBON_H

#include <jansson.h>

#include "jobspec1.h"

/* Decode system.carbon. Output pointers may be NULL and are set only on
 * success. A missing max-delay is represented by -1.
 */
int jobspec1_parse_carbon (json_t *carbon,
                          int *awarep,
                          double *max_delayp,
                          flux_jobspec1_error_t *error);

#endif /* _FLUX_CORE_JOBSPEC1_CARBON_H */
