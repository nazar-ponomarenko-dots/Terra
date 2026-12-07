// Minimal GTK 3 window built through native C interop.
// Build with: terra --compile examples/gtk.t -o gtk-demo
link "gtk-3";
link "gobject-2.0";

// Minimal opaque stand-ins so the generated C compiles without the GTK
// headers; the real definitions come from libgtk-3 at link time.
struct GtkWidget { dummy: c_int; }

extern fn gtk_init(argc: *c_int, argv: ***c_char) -> void;
extern fn gtk_window_new(window_type: c_int) -> *GtkWidget;
extern fn gtk_window_set_title(window: *GtkWidget, title: str) -> void;
extern fn gtk_window_set_default_size(window: *GtkWidget, width: c_int,
                                      height: c_int) -> void;
extern fn gtk_container_add(container: *GtkWidget, widget: *GtkWidget) -> void;
extern fn gtk_box_new(orientation: c_int, spacing: c_int) -> *GtkWidget;
extern fn gtk_box_pack_start(box: *GtkWidget, child: *GtkWidget,
                             expand: c_int, fill: c_int,
                             padding: c_int) -> void;
extern fn gtk_button_new_with_label(label: str) -> *GtkWidget;
extern fn gtk_widget_show_all(widget: *GtkWidget) -> void;
extern fn gtk_main() -> void;
extern fn gtk_main_quit() -> void;
extern fn g_signal_connect_data(instance: *GtkWidget, detailed_signal: str,
                                c_handler: ptr, data: ptr,
                                destroy_data: ptr, connect_flags: c_int) -> c_ulong;

fn on_hello(widget: *GtkWidget, data: ptr) {
    put("Hello from the button!");
}

fn on_quit(widget: *GtkWidget, data: ptr) {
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
