import os
import unittest

import torch
from torch import nn

from vulkan_training import SOFTMAX_SHADER, SoftmaxTraining, hardware_device


@unittest.skipUnless(os.environ.get("KIYOEDIT_TEST_VULKAN") == "1", "hardware Vulkan test is opt-in")
class VulkanTrainingTests(unittest.TestCase):
    def test_gpu_step_matches_cross_entropy_gradient_on_cpu(self):
        self.check_gpu_gradient()

    def test_weighted_gpu_step_matches_cross_entropy_gradient_on_cpu(self):
        self.check_gpu_gradient(torch.tensor([0.1, 0.3, 0.7, 1.0]))

    def check_gpu_gradient(self, class_weights=None):
        wgpu, device, info = hardware_device()
        self.addCleanup(device.destroy)
        self.assertIn(info["adapter_type"], ("DiscreteGPU", "IntegratedGPU"))
        self.assertEqual(info["backend_type"], "Vulkan")
        torch.manual_seed(7)
        features = torch.randn(29, 19)
        labels = torch.arange(len(features)) % 4
        cpu = nn.Linear(features.shape[1], 4)
        gpu = nn.Linear(features.shape[1], 4)
        gpu.load_state_dict(cpu.state_dict())
        rate = 0.03
        loss = nn.functional.cross_entropy(cpu(features), labels, weight=class_weights)
        loss.backward()
        with torch.no_grad():
            cpu.weight -= rate * (cpu.weight.grad + 0.0005 * cpu.weight)
            cpu.bias -= rate * cpu.bias.grad

        shader = device.create_shader_module(code=SOFTMAX_SHADER)
        trainer = SoftmaxTraining(wgpu, device, shader, features, labels.tolist(), gpu, rate,
                                  class_weights=class_weights)
        self.addCleanup(trainer.close)
        self.assertAlmostEqual(trainer.iterate(1), float(loss.detach()), places=5)
        torch.testing.assert_close(gpu.weight, cpu.weight, atol=2e-6, rtol=1e-4)
        torch.testing.assert_close(gpu.bias, cpu.bias, atol=2e-6, rtol=1e-4)
