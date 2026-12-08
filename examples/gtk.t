// Minimal GTK 3 window built through C header auto-import: the prototypes
// come straight from `gtk/gtk.h`, so no `extern fn` declarations are needed.
//
// Build (the GTK headers need their include path):
//   terra --compile examples/gtk.t -o gtk-demo \
//     --cflags "$(pkg-config --cflags gtk+-3.0)"

link "gtk-3";
link "gobject-2.0";

import "gtk/gtk.h";

// GCallback is `void (*)(void)`, so the handlers take no parameters. GTK
// passes the widget and user data anyway; this minimal demo ignores them.
fn on_hello() {
    put("Hello from the button!");
}

fn on_quit() {
    gtk_main_quit();
}

fn main() {
    let argc: c_int = 0;
    let argv: **c_char = null;
    gtk_init(&argc, &argv);

    let window = gtk_window_new(0);
    gtk_window_set_title(window, "Terra + GTK");
    gtk_window_set_default_size(window, 420, 220);

    let box = gtk_box_new(1, 8);   // vertical box, 8 px spacing
    gtk_container_add(window, box);

    let hello = gtk_button_new_with_label("Say hello");
    let quit = gtk_button_new_with_label("Quit");
    gtk_box_pack_start(box, hello, 1, 1, 0);
    gtk_box_pack_start(box, quit, 1, 1, 0);

    g_signal_connect_data(hello, "clicked", &on_hello, null, null, 0);
    g_signal_connect_data(quit, "clicked", &on_quit, null, null, 0);

    gtk_widget_show_all(window);
    gtk_main();
}
