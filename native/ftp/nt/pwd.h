/* Local volumes use Windows ACLs, with no Unix account database. */
struct passwd { char *pw_name; int pw_uid, pw_gid; };
static inline struct passwd *getpwuid(int id) { (void)id; return NULL; }
static inline struct passwd *getpwnam(const char *n) { (void)n; return NULL; }
