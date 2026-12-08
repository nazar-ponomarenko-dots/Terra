// A tiny neural network written in pure Terra: a 2-4-1 MLP with sigmoid
// activations learns XOR with plain SGD. Every buffer is a fixed-size array,
// so no allocator is involved and the program also runs under --safe.
//
// All arithmetic is isolated in Net.predict / Net.train; a GPU backend could
// later replace those loops with kernels without touching the rest.

fn sigmoid(x: float) -> float {
    return 1.0 / (1.0 + @math.exp(-x));
}

// Stateless deterministic pseudo-random value in [0, 1) for weight init.
fn random_value(i: int) -> float {
    let v = @math.exp(float(i) * 0.37) * 100.0;
    return v - @math.floor(v);
}

class Net {
    w1: array[float, 8];   // 2 inputs x 4 hidden
    b1: array[float, 4];
    w2: array[float, 4];   // 4 hidden x 1 output
    b2: float;

    fn init() {
        for i in 0..8 {
            self.w1[i] = random_value(i + 1) - 0.5;
        }
        for j in 0..4 {
            self.b1[j] = random_value(j + 20) - 0.5;
            self.w2[j] = random_value(j + 40) - 0.5;
        }
        self.b2 = random_value(60) - 0.5;
    }

    fn predict(x0: float, x1: float) -> float {
        let hidden: array[float, 4] = [0.0, 0.0, 0.0, 0.0];
        for j in 0..4 {
            hidden[j] = self.b1[j];
        }
        for i in 0..2 {
            let x = i == 0 ? x0 : x1;
            for j in 0..4 {
                hidden[j] = hidden[j] + x * self.w1[i * 4 + j];
            }
        }
        let out = self.b2;
        for j in 0..4 {
            out = out + sigmoid(hidden[j]) * self.w2[j];
        }
        return sigmoid(out);
    }

    fn train(x0: float, x1: float, target: float, rate: float) -> float {
        let hidden: array[float, 4] = [0.0, 0.0, 0.0, 0.0];
        for j in 0..4 {
            hidden[j] = self.b1[j];
        }
        for i in 0..2 {
            let x = i == 0 ? x0 : x1;
            for j in 0..4 {
                hidden[j] = hidden[j] + x * self.w1[i * 4 + j];
            }
        }
        for j in 0..4 {
            hidden[j] = sigmoid(hidden[j]);
        }
        let out = self.b2;
        for j in 0..4 {
            out = out + hidden[j] * self.w2[j];
        }
        out = sigmoid(out);

        let err = out - target;
        let delta_out = err * out * (1.0 - out);
        for j in 0..4 {
            let delta_hidden =
                delta_out * self.w2[j] * hidden[j] * (1.0 - hidden[j]);
            self.w2[j] = self.w2[j] - rate * delta_out * hidden[j];
            self.b1[j] = self.b1[j] - rate * delta_hidden;
            self.w1[0 * 4 + j] = self.w1[0 * 4 + j] - rate * delta_hidden * x0;
            self.w1[1 * 4 + j] = self.w1[1 * 4 + j] - rate * delta_hidden * x1;
        }
        self.b2 = self.b2 - rate * delta_out;
        return err * err;
    }
}

fn main() {
    let net = Net.new;
    net.init();

    let inputs: array[float, 8] = [0.0, 0.0, 0.0, 1.0, 1.0, 0.0, 1.0, 1.0];
    let targets: array[float, 4] = [0.0, 1.0, 1.0, 0.0];

    for epoch in 0..5000 {
        loss = 0.0;
        for k in 0..4 {
            loss = loss + net.train(inputs[k * 2], inputs[k * 2 + 1],
                                    targets[k], 0.5);
        }
        if (epoch % 1000 == 0) {
            put(f"epoch {epoch}: loss = {loss}");
        }
    }

    put("predictions:");
    for k in 0..4 {
        let y = net.predict(inputs[k * 2], inputs[k * 2 + 1]);
        put(f"  {inputs[k * 2]} xor {inputs[k * 2 + 1]} -> {y} (target {targets[k]})");
    }
}
