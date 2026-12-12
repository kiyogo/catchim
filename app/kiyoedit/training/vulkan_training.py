"""Full-batch softmax training on a native Vulkan GPU with portable PyTorch weights."""

import struct

import torch

from policy_models import EDIT_TASKS

SOFTMAX_SHADER = """
struct Settings {
    rows: u32,
    width: u32,
    classes: u32,
    rate: f32,
}

@group(0) @binding(0) var<uniform> config: Settings;
@group(0) @binding(1) var<storage, read> observations: array<f32>;
@group(0) @binding(2) var<storage, read> labels: array<u32>;
@group(0) @binding(3) var<storage, read_write> weights: array<f32>;
@group(0) @binding(4) var<storage, read_write> logits: array<f32>;
@group(0) @binding(5) var<storage, read_write> residuals: array<f32>;
@group(0) @binding(6) var<storage, read> row_weights: array<f32>;

@compute @workgroup_size(64)
fn predict(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x;
    if i >= config.rows * config.classes { return; }
    let row = i / config.classes;
    let kind = i % config.classes;
    let position = kind * config.width;
    var score = weights[position + config.width - 1];
    for (var feature = 0u; feature + 1u < config.width; feature++) {
        score += observations[row * config.width + feature] * weights[position + feature];
    }
    logits[i] = score;
}

@compute @workgroup_size(64)
fn differentiate(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x;
    if i >= config.rows * config.classes { return; }
    let row = i / config.classes;
    let position = row * config.classes;
    var maximum = logits[position];
    for (var kind = 1u; kind < config.classes; kind++) {
        maximum = max(maximum, logits[position + kind]);
    }
    var total = 0.0;
    for (var kind = 0u; kind < config.classes; kind++) {
        total += exp(logits[position + kind] - maximum);
    }
    let gold = select(0.0, 1.0, i % config.classes == labels[row]);
    residuals[i] = (exp(logits[i] - maximum) / total - gold) * row_weights[row];
}

@compute @workgroup_size(64)
fn train_weights(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x;
    if i >= config.width * config.classes { return; }
    let feature = i % config.width;
    let kind = i / config.width;
    var gradient = 0.0;
    for (var row = 0u; row < config.rows; row++) {
        gradient += observations[row * config.width + feature] * residuals[row * config.classes + kind];
    }
    let regularization = select(0.0005 * weights[i], 0.0, feature == config.width - 1u);
    weights[i] -= config.rate * (gradient / f32(config.rows) + regularization);
}
"""


def hardware_device():
    try:
        import wgpu
    except ImportError as error:
        raise ValueError("Vulkan training requires wgpu in the training environment") from error
    adapters = [
        adapter for adapter in wgpu.gpu.enumerate_adapters_sync()
        if adapter.info["backend_type"] == "Vulkan" and adapter.info["adapter_type"] in ("DiscreteGPU", "IntegratedGPU")
    ]
    if not adapters:
        raise ValueError("No hardware Vulkan GPU was found")
    adapter = min(adapters, key=lambda item: item.info["adapter_type"] != "DiscreteGPU")
    return wgpu, adapter.request_device_sync(label="KiyoEdit training"), dict(adapter.info)


class SoftmaxTraining:
    def __init__(self, wgpu, device, shader, features, labels, layer, rate, class_weights=None):
        observations = torch.cat((features, torch.ones((len(features), 1))), dim=1).contiguous()
        self.rows, self.width = observations.shape
        self.classes = layer.out_features
        self.device = device
        self.layer = layer
        self.labels = torch.tensor(labels, dtype=torch.long)
        self.class_weights = class_weights
        row_weights = torch.ones(self.rows, dtype=torch.float32)
        if class_weights is not None:
            row_weights = class_weights[self.labels]
            # The weight update divides by rows. This gives the weighted mean
            # used by cross_entropy, whose denominator is the sum of row weights.
            row_weights = row_weights / row_weights.mean()
        self.buffers = [
            device.create_buffer_with_data(data=struct.pack("<IIIf", self.rows, self.width, self.classes, rate),
                                           usage=wgpu.BufferUsage.UNIFORM),
            device.create_buffer_with_data(data=observations.numpy(), usage=wgpu.BufferUsage.STORAGE),
            device.create_buffer_with_data(data=self.labels.to(torch.int32).numpy(), usage=wgpu.BufferUsage.STORAGE),
            device.create_buffer_with_data(data=torch.cat((layer.weight, layer.bias[:, None]), dim=1).detach().numpy(),
                                           usage=wgpu.BufferUsage.STORAGE | wgpu.BufferUsage.COPY_SRC),
            device.create_buffer(size=self.rows * self.classes * 4,
                                 usage=wgpu.BufferUsage.STORAGE | wgpu.BufferUsage.COPY_SRC),
            device.create_buffer(size=self.rows * self.classes * 4, usage=wgpu.BufferUsage.STORAGE),
            device.create_buffer_with_data(data=row_weights.numpy(), usage=wgpu.BufferUsage.STORAGE),
        ]
        self.passes = [
            self.create_pass(shader, "predict", [0, 1, 3, 4], self.rows * self.classes),
            self.create_pass(shader, "differentiate", [0, 2, 4, 5, 6], self.rows * self.classes),
            self.create_pass(shader, "train_weights", [0, 1, 3, 5], self.width * self.classes),
        ]

    def create_pass(self, shader, name, bindings, count):
        pipeline = self.device.create_compute_pipeline(layout="auto", compute={"module": shader, "entry_point": name})
        group = self.device.create_bind_group(layout=pipeline.get_bind_group_layout(0), entries=[
            {"binding": i, "resource": {"buffer": self.buffers[i]}} for i in bindings
        ])
        return pipeline, group, (count + 63) // 64

    def iterate(self, steps):
        encoder = self.device.create_command_encoder()
        for _ in range(steps):
            for pipeline, group, workgroups in self.passes:
                compute = encoder.begin_compute_pass()
                compute.set_pipeline(pipeline)
                compute.set_bind_group(0, group)
                compute.dispatch_workgroups(workgroups)
                compute.end()
        self.device.queue.submit([encoder.finish()])
        weights = torch.frombuffer(bytearray(self.device.queue.read_buffer(self.buffers[3])), dtype=torch.float32)
        weights = weights.reshape(self.classes, self.width)
        scores = torch.frombuffer(bytearray(self.device.queue.read_buffer(self.buffers[4])), dtype=torch.float32)
        loss = torch.nn.functional.cross_entropy(scores.reshape(self.rows, self.classes), self.labels,
                                                  weight=self.class_weights)
        if not torch.isfinite(weights).all() or not torch.isfinite(loss):
            raise RuntimeError("Vulkan training produced non-finite weights or loss")
        with torch.no_grad():
            self.layer.weight.copy_(weights[:, :-1])
            self.layer.bias.copy_(weights[:, -1])
        return float(loss)

    def close(self):
        for buffer in self.buffers:
            buffer.destroy()


def normalize(features, center, scale):
    features = torch.stack(features)
    center.copy_(features.mean(0))
    scale.copy_(features.std(0, unbiased=False).clamp_min(0.005))
    return (features - center) / scale


class VulkanTrainer:
    def __init__(self, model, paths, action_weights=None):
        self.wgpu, self.device, self.adapter = hardware_device()
        self.heads = []
        try:
            self.fit_features(model, paths, action_weights)
        except BaseException:
            self.close()
            raise

    @torch.no_grad()
    def fit_features(self, model, paths, action_weights):
        actions, action_labels = [], []
        boundaries, boundary_labels = [], []
        for path in paths:
            inputs, task, cut = torch.load(path, weights_only=True)
            evidence = model.encode(*inputs)
            actions.append(torch.cat((evidence.mean(0), evidence.amax(0))))
            action_labels.append(model.decisions.index(task))
            candidates = torch.linspace(0, len(evidence) - 1, 7).round().long().unique()
            for index in candidates.tolist():
                if cut is None or abs(index - (cut - 1)) > 2:
                    boundaries.append(evidence[index])
                    boundary_labels.append(0)
            if cut is not None:
                boundaries.append(evidence[cut - 1])
                boundary_labels.append(EDIT_TASKS.index(task) + 1)
        shader = self.device.create_shader_module(code=SOFTMAX_SHADER)
        action_features = normalize(actions, model.action_mean, model.action_scale)
        boundary_features = normalize(boundaries, model.boundary_mean, model.boundary_scale)
        self.heads.append(SoftmaxTraining(self.wgpu, self.device, shader,
                                         action_features, action_labels, model.action, rate=0.02,
                                         class_weights=action_weights))
        self.heads.append(SoftmaxTraining(self.wgpu, self.device, shader,
                                         boundary_features, boundary_labels, model.boundary, rate=0.04))

    def epoch(self):
        return sum(head.iterate(16) for head in self.heads)

    def close(self):
        for head in self.heads:
            head.close()
        self.device.destroy()
