import pathlib
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]


class OtaRetryTest(unittest.TestCase):
    def test_failed_attempt_waits_before_retrying(self):
        source = (ROOT / "main/rr1_ota.c").read_text()
        task = source.split("void rr1_ota_task", 1)[1]
        after_failure = task.split("attempt %d failed", 1)[1]

        self.assertIn("vTaskDelay(OTA_RETRY_DELAY_MS", after_failure)


if __name__ == "__main__":
    unittest.main()
