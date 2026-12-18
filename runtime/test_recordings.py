"""Offline test with Pollen's two locally cached animation libraries."""
import math
import os
import unittest

os.environ["HF_HUB_OFFLINE"] = "1"

import numpy as np
from reachy_mini.kinematics.analytical_kinematics import AnalyticalKinematics
from reachy_mini.motion.recorded_move import DEFAULT_DATASETS, RecordedMoves
from sticky.sticky_motion_daemon import HEAD_LIMITS, fit_recording


class RecordedTargets(unittest.TestCase):
    def test_all_cached_recordings(self):
        # Use the native controller's conversion to ticks, including truncation.
        limits = HEAD_LIMITS + ((0, 4095), (0, 4095))
        for dataset in DEFAULT_DATASETS:
            library = RecordedMoves(dataset)
            self.assertTrue(library.list_moves())
            adjusted = frames = 0
            for name in library.list_moves():
                original = library.get(name)
                ik = AnalyticalKinematics()
                fitted = fit_recording(original, ik)
                self.assertEqual(fitted.duration, original.duration)
                changed = False
                for t in np.arange(0, original.timestamps[-1] - 1e-6, .02):
                    head, ears, yaw = fitted.evaluate(t)
                    joints = ik.ik(head, body_yaw=yaw)
                    values = np.concatenate((joints, ears))
                    for index, (angle, (lo, hi)) in enumerate(zip(values, limits, strict=True)):
                        tick = int(4096 * (math.pi + angle) / math.tau)
                        self.assertTrue(lo <= tick <= hi, (name, t, index+10, tick))
                    if not changed:
                        h, a, y = original.evaluate(t)
                        changed = y != yaw or not np.array_equal(h, head) or not np.array_equal(a, ears)
                    frames += 1
                if name == "simple_nod":
                    self.assertFalse(changed)
                adjusted += changed
            print(dataset, len(library.list_moves()), "moves,", frames, "samples,", adjusted, "adapted")


if __name__ == "__main__":
    unittest.main()
