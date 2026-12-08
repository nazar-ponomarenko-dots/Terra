// A tiny neural network written in pure Terra: a 2-4-1 MLP with sigmoid
// activations learns XOR with plain SGD. Every buffer is a fixed-size array,
// so no allocator is involved and the program also runs under --safe.
//
// All arithmetic is isolated in Net.forward / Net.train; a GPU backend could
// later replace those loops with kernels without touching the rest.

import math;

fn sigmoid(x: float) -> float {
    return 1.0 / (1.0 + @math.exp(-x));
}

fn sigmoid_prime(activated: float) -> float {
    return activated * (1.0 - activated);
}

// Stateless deterministic pseudo-random value in [0, 1) for weight init.
fn random_value(i: int) -> float {
    let v = @math.exp(float(i) * 0.37) * 100.0;
    return v - @math.floor(v);
}

record Sample {
    x0: float;
    x1: float;
    target: float;
}

class Net {
    w1: array[array[float, 4], 2];  // [input][hidden]
    b1: array[float, 4];
    w2: array[float, 4];            // [hidden]
    b2: float;

    fn init() {
        for i in 0..2 {
            for j in 0..4 {
                self.w1[i][j] = random_value(i * 4 + j + 1) - 0.5;
            }
        }
        for j in 0..4 {
            self.b1[j] = random_value(j + 20) - 0.5;
            self.w2[j] = random_value(j + 40) - 0.5;
        }
        self.b2 = random_value(60) - 0.5;
    }

    // Runs the network and fills `hidden` with the activated hidden layer.
    fn forward(x0: float, x1: float, hidden: slice[float]) -> float {
        for j in 0..4 {
            hidden[j] = sigmoid(self.b1[j] +
                                x0 * self.w1[0][j] + x1 * self.w1[1][j]);
        }
        let out = self.b2;
        for j in 0..4 {
            out = out + hidden[j] * self.w2[j];
        }
        return sigmoid(out);
    }

    fn predict(x0: float, x1: float) -> float {
        let hidden: array[float, 4] = [0.0, 0.0, 0.0, 0.0];
        return self.forward(x0, x1, hidden[0:]);
    }

    fn train(x0: float, x1: float, target: float, rate: float) -> float {
        let hidden: array[float, 4] = [0.0, 0.0, 0.0, 0.0];
        let out = self.forward(x0, x1, hidden[0:]);

        let err = out - target;
        let delta_out = err * sigmoid_prime(out);
        for j in 0..4 {
            let delta_hidden = delta_out * self.w2[j] * sigmoid_prime(hidden[j]);
            self.w2[j] = self.w2[j] - rate * delta_out * hidden[j];
            self.b1[j] = self.b1[j] - rate * delta_hidden;
            self.w1[0][j] = self.w1[0][j] - rate * delta_hidden * x0;
            self.w1[1][j] = self.w1[1][j] - rate * delta_hidden * x1;
        }
        self.b2 = self.b2 - rate * delta_out;
        return err * err;
    }
}

fn main() {
    let net = Net.new;
    net.init();

    let samples: array[Sample, 4] = [
        Sample { x0: 0.0, x1: 0.0, target: 0.0 },
        Sample { x0: 0.0, x1: 1.0, target: 1.0 },
        Sample { x0: 1.0, x1: 0.0, target: 1.0 },
        Sample { x0: 1.0, x1: 1.0, target: 0.0 },
    ];

    for epoch in 0..5000 {
        loss = 0.0;
        for sample in samples {
            loss = loss + net.train(sample.x0, sample.x1, sample.target, 0.5);
        }
        if (epoch % 1000 == 0) {
            put(f"epoch {epoch}: loss = {loss}");
        }
    }

    put("predictions:");
    for sample in samples {
        let y = net.predict(sample.x0, sample.x1);
        put(f"  {sample.x0} xor {sample.x1} -> {y} (target {sample.target})");
    }
}
