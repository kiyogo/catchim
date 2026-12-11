"""Pinned, frozen DINOv2 descriptors for visual context around a cut."""

from functools import lru_cache
import os

import torch
from torch.nn import functional as F

MODEL = "facebook/dinov2-small"
REVISION = "ed25f3a31f01632728cabb09d1542f84ab7b0056"
NAME = f"{MODEL}@{REVISION}"
SIZE = 112
CHANNELS = 384
BATCH = 16


@lru_cache(maxsize=1)
def encoder():
    os.environ.setdefault("HF_HUB_DISABLE_TELEMETRY", "1")
    try:
        from transformers import Dinov2Model
    except ImportError as error:
        raise ValueError("DINOv2 requires the Transformers dependency in the training README") from error
    return Dinov2Model.from_pretrained(MODEL, revision=REVISION, use_safetensors=True).requires_grad_(False).eval()


def boundary_pairs(count, stride):
    boundaries = torch.arange(1, count)
    sampled = torch.arange(0, count, stride)
    if sampled[-1] != count - 1:
        sampled = torch.cat((sampled, torch.tensor([count - 1])))
    before = torch.searchsorted(sampled, boundaries - 1, right=True) - 1
    after = torch.searchsorted(sampled, boundaries)
    return sampled, before, after


@torch.no_grad()
def context_deltas(video, stride, include_appearance=False):
    sampled, before, after = boundary_pairs(len(video), stride)
    inputs = video[sampled].float() / 255
    mean = torch.tensor([0.485, 0.456, 0.406])[None, :, None, None]
    std = torch.tensor([0.229, 0.224, 0.225])[None, :, None, None]
    backbone = encoder()
    features = torch.cat([
        backbone(pixel_values=(batch - mean) / std).last_hidden_state[:, 0]
        for batch in inputs.split(BATCH)
    ])
    features = F.normalize(features, dim=1)
    first, second = features[before], features[after]
    changes = (second - first).abs()
    if include_appearance:
        return torch.cat((changes, (first + second) * 0.5), dim=1)
    return changes
