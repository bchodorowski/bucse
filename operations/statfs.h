// needs <sys/statvfs.h> and <stdint.h>
int bucse_statfs(const char *path, struct statvfs *stbuf);

// Parses -o space_reserve: "P%", "SIZE" or "P%+SIZE", P from 0 to 50, SIZE
// in bytes or with K, M, G or T (units of 1024). Returns 0 if it is valid.
int parseSpaceReserve(const char *text, unsigned *percent, uint64_t *bytes);

// Sets the reserve statfs reports as used (P% of the total, plus SIZE).
void setSpaceReserve(unsigned percent, uint64_t bytes);
