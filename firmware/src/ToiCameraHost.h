#pragma once

#include <Arduino.h>

// CamS3 camera on the Jax StopWatch: SoftAP "ToiCamera", live finder,
// photo capture, and a Portuguese description from the ToiCamera Worker.
// Only compiled into the StopWatch firmware.
namespace ToiCameraHost {
  bool active();
  // Opens the finder. pairIfMissing runs the CamS3 pairing flow (Ajustes).
  // From the home swipe, pairIfMissing is false and a missing camera times out.
  bool open(bool pairIfMissing = true);
  void close();
  // Consumes A/B while the camera UI is open.
  bool handleButtons(unsigned long now);
  bool handleTouch();
  void update(unsigned long now);
}
