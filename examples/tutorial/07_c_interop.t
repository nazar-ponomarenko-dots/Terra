// Lesson 07: talking to C.
//
// `import "header.h"` reads the header's prototypes, so its functions are
// callable without writing `extern fn` yourself. Native calls are unchecked
// and therefore live inside `unsafe { }` in --safe builds. A file that is all
// native code can write `unsafe;` once at the top instead.

import "stdio.h";

fn main() {
    unsafe {
        puts("lesson 07: calling C");
        printf("%d + %d = %d\n", 2, 3, 5);
    }
    put("tutorial 07 passed");
}
