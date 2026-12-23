#ifndef METRICS_H
#define METRICS_H

#include <stddef.h>

/* Takes the first CPU snapshot. Call once at startup. */
void metrics_init(void);

/* Reads every metric and writes it into out as a JSON object.
 *
 * CPU usage is the average since the previous call (or since metrics_init),
 * so this function never sleeps.
 *
 * Returns 0 on success, -1 if out was too small (out is then incomplete). */
int calculate_metrics(char *out, size_t out_size);

#endif
