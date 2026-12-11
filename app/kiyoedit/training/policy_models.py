"""Learned frame-boundary policies and the joint action decoder."""

from dataclasses import dataclass

import torch
from torch import nn
from torch.nn import functional as F

import vision

BANDS = 12
EDIT_TASKS = ("split", "trim-start", "trim-end")
DECISIONS = ("keep", *EDIT_TASKS)
ASSEMBLY_DECISIONS = (*DECISIONS, "drop")


@dataclass(frozen=True)
class Decision:
    task: str
    cut: int | None


def visual_encoder():
    return nn.Sequential(
        nn.Conv2d(3, 12, 3, padding=1), nn.GELU(), nn.AvgPool2d(3),
        nn.Conv2d(12, 24, 3, padding=1), nn.GELU(), nn.AdaptiveAvgPool2d(2), nn.Flatten(),
    )


class CutPolicy(nn.Module):
    def __init__(self, semantic=False):
        super().__init__()
        self.semantic = semantic
        self.vision = visual_encoder()
        self.audio = nn.Sequential(nn.Linear(BANDS, 16), nn.GELU())
        channels = 96 + 16 + (vision.CHANNELS if semantic else 0)
        self.rank = nn.Sequential(nn.Linear(channels, 32), nn.GELU(), nn.Linear(32, 1))

    def forward(self, frames, audio, context):
        visual = self.vision(frames.float() / 255.0)
        audio = self.audio(audio)
        delta = torch.cat(
            ((visual[1:] - visual[:-1]).abs(), (audio[1:] - audio[:-1]).abs(), context), dim=1
        )
        return self.rank(delta).squeeze(1)


class JointPolicy(nn.Module):
    def __init__(self, semantic=False, decisions=DECISIONS):
        super().__init__()
        self.semantic = semantic
        self.decisions = decisions
        self.vision = visual_encoder()
        self.audio = nn.Sequential(nn.Linear(BANDS, 16), nn.GELU())
        self.appearance = semantic and "drop" in decisions
        context = vision.CHANNELS * (1 + self.appearance) if semantic else 0
        channels = (96 + 16) * 3 + context
        self.boundary = nn.Sequential(nn.Linear(channels, 64), nn.GELU())
        self.rank = nn.Linear(64, len(EDIT_TASKS))
        self.action = nn.Sequential(nn.Linear(128, 48), nn.GELU(), nn.Linear(48, len(decisions)))

    def encode(self, frames, audio, context):
        encoded = torch.cat((self.vision(frames.float() / 255.0), self.audio(audio)), dim=1)
        counts = torch.arange(1, len(encoded), dtype=encoded.dtype, device=encoded.device)[:, None]
        # Use directional context. Removing a quiet lead-in and a quiet tail
        # can share the same local discontinuity but have different context.
        left = encoded[:-1].cumsum(0) / counts
        right = (encoded[1:].flip(0).cumsum(0) / counts).flip(0)
        delta = (encoded[1:] - encoded[:-1]).abs()
        return self.boundary(torch.cat((left, right, delta, context), dim=1))

    def classify(self, average, peak):
        return self.action(torch.cat((average, peak)))

    def forward(self, frames, audio, context):
        evidence = self.encode(frames, audio, context)
        return self.classify(evidence.mean(0), evidence.amax(0)), self.rank(evidence)

    def loss(self, features, decision):
        kinds, boundaries = self(*features)
        kind = self.decisions.index(decision.task)
        loss = F.cross_entropy(kinds[None, :], torch.tensor([kind], device=kinds.device))
        if decision.cut is not None:
            target = torch.tensor([decision.cut - 1], device=kinds.device)
            loss = loss + F.cross_entropy(boundaries[:, kind - 1][None, :], target)
        return loss


class FeaturePolicy(nn.Module):
    """Learn action and boundary classifiers over audiovisual window features."""

    def __init__(self, semantic=False, decisions=DECISIONS):
        super().__init__()
        self.semantic = semantic
        self.decisions = decisions
        self.appearance = semantic and "drop" in decisions
        context = vision.CHANNELS * (1 + self.appearance) if semantic else 0
        width = 48 + BANDS + 4 + context
        self.action = nn.Linear(width * 2, len(decisions))
        self.boundary = nn.Linear(width, len(DECISIONS))
        self.register_buffer("action_mean", torch.zeros(width * 2))
        self.register_buffer("action_scale", torch.ones(width * 2))
        self.register_buffer("boundary_mean", torch.zeros(width))
        self.register_buffer("boundary_scale", torch.ones(width))

    def encode(self, frames, audio, context):
        frames = frames.float() / 255
        spatial = F.avg_pool2d((frames[1:] - frames[:-1]).abs(), 6).flatten(1)
        audio_change = (audio[1:] - audio[:-1]).abs()
        change = torch.cat((spatial.mean(1, keepdim=True),
                            audio_change.mean(1, keepdim=True)), dim=1)
        counts = torch.arange(1, len(change) + 1, dtype=change.dtype, device=change.device)[:, None]
        leading = change.cumsum(0) / counts
        trailing = (change.flip(0).cumsum(0) / counts).flip(0)
        return torch.cat((spatial, audio_change, leading, trailing, context), dim=1)

    def classify(self, average, peak):
        return self.action((torch.cat((average, peak)) - self.action_mean) / self.action_scale)

    def rank(self, evidence):
        scores = self.boundary((evidence - self.boundary_mean) / self.boundary_scale)
        return scores[:, 1:] - scores[:, :1]


def fit_ridge(rows, target, penalty):
    bias = target.mean(dim=0)
    system = rows.T @ rows + penalty * torch.eye(rows.size(1), dtype=rows.dtype)
    weights = torch.linalg.solve(system, rows.T @ (target - bias))
    return weights, bias


def choose(kinds, frames, decisions=DECISIONS):
    if not torch.isfinite(kinds).all():
        raise ValueError("Policy generated non-finite action scores")
    task = decisions[int(kinds.argmax())]
    return Decision(task, int(frames[EDIT_TASKS.index(task)]) if task in EDIT_TASKS else None)


def decision_metrics(comparisons, decisions=DECISIONS):
    matrix = {truth: {guess: 0 for guess in decisions} for truth in decisions}
    total = accurate = within_two = 0
    correct_edits = frame_error = 0
    for truth, guess in comparisons:
        total += 1
        matrix[truth.task][guess.task] += 1
        if truth.task == guess.task:
            accurate += 1
            if truth.cut is None:
                within_two += 1
            else:
                error = abs(truth.cut - guess.cut)
                within_two += error <= 2
                correct_edits += 1
                frame_error += error
    keep_count = sum(matrix["keep"].values())
    return {
        "clips": total,
        "action_accuracy": accurate / total,
        "always_keep_action_accuracy": keep_count / total,
        "correct_action_within_two_frames": within_two / total,
        "mean_error_frames_on_correct_edits": frame_error / correct_edits if correct_edits else None,
        "false_edit_rate_on_keep": (keep_count - matrix["keep"]["keep"]) / keep_count if keep_count else None,
        "confusion_matrix": matrix,
    }
