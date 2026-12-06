These tests run `src/crsf_rx.cpp` on the host, over a stand-in for Arduino's
`Serial`, `Serial1` and `millis()` in `stubs/`.

`test_version.cpp` checks ELRS version detection and packet rate decoding.
It feeds device info frames laid out byte for byte as ELRS 3.x and 4.x
receivers send them and checks:

- the device ping sent to the receiver, byte for byte, once a second until it answers
- `rf_Mode` decoding with the 3.x table, the 4.x table, and the fallback used before an answer arrives
- that the version is forgotten and asked for again after the receiver goes quiet
- that replies from other devices, non-ELRS replies and truncated frames are ignored
- that TBS builds send no ping

From the repository root, with g++ (MinGW on Windows):

```sh
g++ -std=c++11 -O2 -Wall -Wextra -Werror -static -DPIN_RX=1 -DPIN_TX=2 -Itests/crsf_rx_host/stubs -Isrc tests/crsf_rx_host/test_version.cpp src/crsf_rx.cpp src/crsf_tx.cpp src/crsf_crc.cpp -o tests/crsf_rx_host/test_version
tests/crsf_rx_host/test_version
```

`-static` is only needed on Windows, where the test otherwise looks for the
compiler's runtime DLLs next to the executable.
