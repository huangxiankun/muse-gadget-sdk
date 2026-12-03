# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

from __future__ import annotations

import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


class MuseVmProxyRoutingTest(unittest.TestCase):
    def test_noise_control_connection_uses_configured_proxy(self) -> None:
        source = (ROOT / "main" / "noise_control.cpp").read_text()
        self.assertIn('#include "muse_proxy.h"', source)
        self.assertIn("muse_proxy_on()", source)
        self.assertIn(
            "muse_proxy_tls_connect(tls_host, static_cast<int>(strlen(tls_host)),",
            source,
        )
        self.assertIn("network_proxy_tls_connect(tls_host", source)

    def test_qwen_tts_is_direct_even_when_device_socks5_is_configured(self):
        source = (ROOT / "components/muse/muse_qwen_tts.c").read_text()
        self.assertNotIn("muse_proxy_tls_connect", source)
        self.assertNotIn("muse_proxy_transport_new", source)
        self.assertNotIn("muse_proxy_on", source)
        self.assertIn("esp_tls_conn_new_async(endpoint.host", source)
        self.assertIn("esp_tls_conn_new_sync(endpoint.host", source)
        self.assertIn('"TTS route=direct gen=%u"', source)

    def test_muse_chat_connection_uses_configured_proxy(self) -> None:
        source = (ROOT / "components" / "muse" / "muse_chat_session.cpp").read_text()
        self.assertIn('#include "muse_proxy.h"', source)
        self.assertIn(
            "muse_proxy_tls_connect(s_host, strlen(s_host), NOISE_PORT, &cfg, c.tls)",
            source,
        )


if __name__ == "__main__":
    unittest.main()
