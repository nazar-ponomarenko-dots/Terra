// C header auto-import: functions from `import "header.h"` are callable
// without manual `extern fn` declarations. The compiler parses the header's
// prototypes, so typos and wrong argument counts fail at compile time.
import "stdio.h";
import "string.h";

fn main() {
    unsafe {
        puts("puts imported from stdio.h");
        printf("strlen(\"tesseract\") = %zu\n", strlen("tesseract"));
        assert(strcmp("same", "same") == 0);
        printf("strcmp agrees the strings are equal\n");
    }
}
