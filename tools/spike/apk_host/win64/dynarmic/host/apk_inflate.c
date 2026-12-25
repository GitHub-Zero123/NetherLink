// The repository's bundled zlib inflater, built as in FreeType's ftgzip.c.
// No host file APIs: APK entries are read into explicit bounded buffers.
#include <stdlib.h>
#include <string.h>
#define ft_memcpy memcpy
#define ft_memset memset
#define ft_memcmp memcmp
#define ZEXTERN   static
#define ZEXPORT
#define Z_SOLO      1
#define Z_FREETYPE  1
#define HAVE_MEMCPY 1
#define MY_ZCALLOC
#include "zutil.c"
#include "inffast.c"
#include "inflate.c"
#include "inftrees.c"
#include "adler32.c"
#include "crc32.c"

static void* allocate(void* user, unsigned count, unsigned size) {
    (void)user;
    return calloc(count, size);
}
static void release(void* user, void* p) {
    (void)user;
    free(p);
}
int nl_inflate(unsigned char* input, unsigned length, unsigned char* output, unsigned size) {
    z_stream      s = {0};
    unsigned char empty;
    s.zalloc    = allocate;
    s.zfree     = release;
    s.next_in   = input;
    s.avail_in  = length;
    s.next_out  = size ? output : &empty;
    s.avail_out = size ? size : 1;
    if (inflateInit2(&s, -MAX_WBITS) != Z_OK) return 0;
    int ok = inflate(&s, Z_FINISH) == Z_STREAM_END && s.total_in == length && s.total_out == size;
    inflateEnd(&s);
    return ok;
}
unsigned nl_crc(const unsigned char* p, unsigned size) { return (unsigned)crc32(0, p, size); }
