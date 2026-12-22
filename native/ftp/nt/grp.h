/* No Unix group database on the pre-boot host. */
struct group { char *gr_name, **gr_mem; int gr_gid; };
static inline struct group *getgrgid(int id) { (void)id; return NULL; }
static inline struct group *getgrnam(const char *n) { (void)n; return NULL; }
