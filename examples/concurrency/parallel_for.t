/* OpenMP data parallelism. `parallel for` lowers to `#pragma omp parallel
 * for`; the pragma is guarded by `#ifdef _OPENMP`, so the program also builds
 * and runs sequentially without -fopenmp. Each iteration writes its own
 * element, so there is no data race. In --safe mode a parallel loop is an
 * unchecked construct and must sit inside `unsafe { ... }`. */
fn main() {
    let values: array[int, 8] = [0, 0, 0, 0, 0, 0, 0, 0];
    unsafe {
        parallel for i in 0..8 {
            values[i] = i * i;
        }
        parallel for (j = 0; j < 8; j += 1) {
            values[j] += 1;
        }
    }
    let total = 0;
    for k in 0..8 {
        total += values[k];
    }
    put(total);
}
