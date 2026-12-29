#pragma once

#include <Arduino.h>

// CamS3 camera on the Jax StopWatch: SoftAP "ToiCamera", live finder,
// photo capture, and a Portuguese description from the ToiCamera Worker.
// Only compiled into the StopWatch firmware.
namespace ToiCameraHost {
  bool active();
  // Opens the finder. Returns false if a voice session is busy.
  bool open();
  // One-shot from the Jax home screen: connect, capture, describe, then return.
  bool snap();
  void close();
  // Consumes A/B while the camera UI is open.
  bool handleButtons(unsigned long now);
  bool handleTouch();
  void update(unsigned long now);
}
