/* A program built against the headers of an older release.  It must not
   link: see PT_Init in peertalk.h. */

int PT_Init(void **ctx, const char *name);

int main(void)
{
    void *ctx;

    return PT_Init(&ctx, "old");
}
