#ifndef RGDB_SYSCONF_H
#define RGDB_SYSCONF_H

/*
 * Compile-time defaults for the storage engine. The pager and B-tree APIs
 * accept page_size and slot_count explicitly; these values document the
 * baseline geometry used by the engine and tests should not rely on them.
 */
#define RGDB_DEFAULT_PAGE_SIZE (4096)
#define RGDB_DEFAULT_CACHE_SLOTS (64)

#endif
