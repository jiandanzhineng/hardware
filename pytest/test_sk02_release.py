import unittest
from unittest.mock import Mock, patch

from virtual_devices import SK02Device


class ReleaseTests(unittest.TestCase):
    def setUp(self):
        clock = patch("virtual_devices.time.monotonic", return_value=100)
        self.now = clock.start()
        self.addCleanup(clock.stop)
        self.device = SK02Device("offline-test")
        self.device._send_property_response = Mock()
        self.pulse = self.device._trigger_unlock_pulse = Mock()

    def write(self, value, key="game_guard"):
        self.device._process_mqtt_message({"method": "update", key: value})

    def test_process_loss(self):
        self.write(1)
        self.assertEqual(self.device.properties["open"]["value"], 1)
        self.now.return_value = 110
        self.write(2)
        self.now.return_value = 139
        self.device._check_deadline()
        self.pulse.assert_not_called()
        self.now.return_value = 140
        self.device._check_deadline()
        self.write(2)
        self.device._check_deadline()
        self.pulse.assert_called_once_with("ttl_expired")
        self.assertEqual(self.device.properties["lock_ttl"]["value"], 0)

    def test_late_message_before_next_poll(self):
        self.write(1)
        self.now.return_value = 131
        self.write(2)
        self.pulse.assert_called_once()
        self.assertFalse(self.device._guard_active)

    def test_explicit_release_cancels_guard(self):
        self.write(1)
        self.write(1, "open")
        self.write(2)
        self.now.return_value = 145
        self.device._check_deadline()
        self.pulse.assert_called_once_with("set_open")

    def test_no_legacy_override(self):
        self.write(1)
        self.write(0, "open")
        self.write(600, "lock_ttl")
        self.assertEqual(self.device.properties["open"]["value"], 1)
        self.now.return_value = 131
        self.device._check_deadline()
        self.pulse.assert_called_once_with("ttl_expired")
