link "gtk-3";
link "gobject-2.0";

fn on_hello() {
    put("Hello from the button!");
}

fn on_quit() {
    @gtk.gtk_main_quit();
}

fn main() {
    let argc: c_int = 0;
    let argv: **c_char = null;
    @gtk.gtk_init(&argc, &argv);

    let window = @gtk.gtk_window_new(0);
    @gtk.gtk_window_set_title(window, "Terra + GTK");
    @gtk.gtk_window_set_default_size(window, 420, 220);

    let box = @gtk.gtk_box_new(1, 8);
    @gtk.gtk_container_add(window, box);

    let hello = @gtk.gtk_button_new_with_label("Say hello");
    let quit = @gtk.gtk_button_new_with_label("Quit");
    @gtk.gtk_box_pack_start(box, hello, 1, 1, 0);
    @gtk.gtk_box_pack_start(box, quit, 1, 1, 0);

    @gtk.g_signal_connect_data(hello, "clicked", &on_hello, null, null, 0);
    @gtk.g_signal_connect_data(quit, "clicked", &on_quit, null, null, 0);

    @gtk.gtk_widget_show_all(window);
    @gtk.gtk_main();
}
