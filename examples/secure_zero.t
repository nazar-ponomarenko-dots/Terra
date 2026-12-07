fn main() {
    let secret: array[u8, 4] = [83, 69, 67, 82];
    let bytes: slice[u8] = secret[0:4];

    // Wipe the byte view before the local storage leaves this function.
    secure_zero(bytes);
}
