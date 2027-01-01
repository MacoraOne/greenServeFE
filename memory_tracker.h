#ifndef GSFE_MEMORY_TRACKER_H
#define GSFE_MEMORY_TRACKER_H
#include "memory_api.h"
#ifndef GS_MEMORY_CATEGORY
#define GS_MEMORY_CATEGORY GS_MEMORY_CATEGORY_VM_RUNTIME
#endif
/* Translation-unit allocation routing. Unknown libc-owned pointers are safely
   passed through by the tracker when they are freed or reallocated. */
#define malloc(n) gs_memory_allocate_category(GS_MEMORY_CATEGORY, (n))
#define calloc(n,s) gs_memory_callocate_category(GS_MEMORY_CATEGORY, (n), (s))
#define realloc(p,n) gs_memory_reallocate_category(GS_MEMORY_CATEGORY, (p), (n))
#define free(p) gs_memory_deallocate((p))
#define strdup(s) gs_memory_strdup_category(GS_MEMORY_CATEGORY, (s))
#endif
