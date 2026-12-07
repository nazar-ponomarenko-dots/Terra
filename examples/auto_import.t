// C header auto-import: functions from `import "header.h"` are callable
// without manual `extern fn` declarations. The compiler parses the header's
// prototypes, so typos and wrong argument counts fail at compile time.
// Prototypes that come from macros are not discovered (see math.h); the
// built-in math module covers those.
import "stdio.h";
import "string.h";
import "stdlib.h";

fn main() {
    unsafe {
        puts("puts imported from stdio.h");
        printf("strlen(\"tesseract\") = %zu\n", strlen("tesseract"));
        assert(strcmp("same", "same") == 0);
        printf("strcmp agrees the strings are equal\n");
        srand(0);                       // void-returning C function
        if (strchr("tesseract", 101) != null)
            puts("strchr is callable");
        if (strstr("tesseract", "ess") != null)
            puts("strstr is callable");
    }
}
