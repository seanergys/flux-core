/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0-only
\************************************************************/

#ifndef _FLUX_CORE_JOBSPEC1_POWER_H
#define _FLUX_CORE_JOBSPEC1_POWER_H

#include <jansson.h>

#include "jobspec1.h"

/* Decode system.power. Output pointers may be NULL and are set only on
 * success. A missing min-percent is represented by -1.
 */
int jobspec1_parse_power (json_t *power,
                         int *awarep,
                         double *min_percentp,
                         flux_jobspec1_error_t *error);

#endif /* _FLUX_CORE_JOBSPEC1_POWER_H */
