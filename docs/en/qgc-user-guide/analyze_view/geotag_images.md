# GeoTag Images (Analyze View)

The _GeoTag Images_ screen (**Analyze > GeoTag Images**) allows you to geotag images from a survey mission using information in the flight log or telemetry log.

The log file can be:

- A _PX4_ flight log (`.ulg`).
- An _ArduPilot_ flight log (`.bin`).
- A telemetry log (`.tlog`) recorded by _QGroundControl_.
  The camera must report each capture over MAVLink, with `CAMERA_IMAGE_CAPTURED` or `CAMERA_FEEDBACK` messages.

Select the log file, image directory and (optionally) output directory for geotagged images using the buttons provided.
Click **Start Tagging** to generate the geotagged images.
