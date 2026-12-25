#include <errno.h>
#include <jni.h>
#include <stddef.h>
#include <xhook.h>

// Bionic's <string.h> marks strlen pure. The hook has side effects, so use the
// plain C declaration and -fno-builtin-strlen to keep all three PLT calls.
extern size_t strlen(const char*);
typedef size_t (*StringLength)(const char*);
static void* original;
static int hits;
static jint original_length;

static size_t double_length(const char* input) {
    ++hits;
    if (!original || original == (void*)double_length) return (size_t)-1;
    size_t length = ((StringLength)original)(input);
    original_length = (jint)length;
    return length * 2;
}

static int replace(void* target, void** previous, int* refresh, int* error) {
    int rc = xhook_register("/libogstrlen[.]so$", "strlen", target, previous);
    errno = 0;
    *refresh = rc == 0 ? xhook_refresh(0) : -1;
    *error = *refresh != 0 ? errno : 0;
    xhook_clear();  // Clears the scan cache and registrations, leaving the PLT entry in place.
    return rc;
}

JNIEXPORT jintArray JNICALL Java_org_ogplay_probe_XHookProbe_measure(JNIEnv* env, jclass type, jboolean protection) {
    (void)type;
    xhook_enable_sigsegv_protection(protection);
    hits = 0;
    original_length = -1;
    jint before = (jint)strlen("Hello");
    int before_hits = hits;
    int refresh = -1, restore = -1, restore_refresh = -1;
    int error, restore_error = 0;
    int reg = replace((void*)double_length, &original, &refresh, &error);
    jint during = (jint)strlen("Hello");
    int during_hits = hits - before_hits;
    jint original_value = original_length;
    if (original) restore = replace(original, NULL, &restore_refresh, &restore_error);
    jint after = (jint)strlen("Hello");
    int after_hits = hits - before_hits - during_hits;
    if (after_hits == 0) original = NULL;
    xhook_enable_sigsegv_protection(1);

    const jint values[] = {before, during,  after,   original_value,  before_hits, during_hits,  after_hits,
                           reg,    refresh, restore, restore_refresh, error,       restore_error};
    jsize count = sizeof(values) / sizeof(values[0]);
    jintArray result = (*env)->NewIntArray(env, count);
    if (result) (*env)->SetIntArrayRegion(env, result, 0, count, values);
    return result;
}
