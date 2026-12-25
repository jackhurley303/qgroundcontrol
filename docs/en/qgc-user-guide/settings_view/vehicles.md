# Vehicles

The **Vehicles** page keeps a library of the vehicles that you own. A vehicle does not have to be connected to be
in the library.

_QGroundControl_ keeps each vehicle in its own `.vehicle` file in the **Vehicles** folder of the
[Application Load/Save Path](general.md#load_save_path). The page shows the folder at the top. You can copy a `.vehicle` file to
another computer. When a file in the folder changes outside _QGroundControl_, the list updates.

## Vehicle List

Each row shows the vehicle's image, its name and its type.

- Click the edit button to change a vehicle.
- Click the delete button to delete a vehicle. After you confirm, this deletes its file.
- Turn on **Show inactive vehicles** to also show the vehicles that are not active.
- Click **Add** to add a new vehicle.

## Edit a Vehicle

The dialog keeps your changes until you click **Save**. **Cancel** discards them.
While a vehicle is connected, **Fill from Connected Vehicle** sets the **Type**, **Firmware** and **Firmware Version**
that the vehicle reports and a vehicle file can hold. It sets **Firmware Version** only together with **Firmware**.

- **Identity**: the **Name**, **Manufacturer** and **Model**. A vehicle must have a name.
- **Active**: turn off for a vehicle that you no longer fly. The list hides it unless **Show inactive vehicles** is on.
- **Image**: click **Browse…** to pick a PNG, JPEG, BMP or GIF file, or type its path and click **Import**.
  **Clear Image** removes the image. Both take effect when you click **Save**. An image file of up to 2 MB with no edge longer than 2048 pixels is kept as it
  is. Any other image is saved as a JPEG, or as a PNG if it has transparency, and an edge longer than 2048 pixels is
  scaled down to 2048 pixels. A GIF saved this way loses its animation.
- **Frame**: the vehicle **Type**, the **Weight** and **Max Payload** in the weight units of the
  [General](general.md) page, and the **Max Flight Time** in minutes.
- **Battery**: click **Add Battery** to add a battery, then enter its number of **Cells** and its **Capacity** in mAh.
- **Flight Controller**: the **Hardware**, the **Firmware** and the **Firmware Version**.
- **Registration**: the **Registration #** and the **Serial #**.
- **Sensors**: click **Add Sensor** to add a sensor, then enter its **Type** and **Model**.
- **Notes**: any other text.

**Weight** and **Max Payload** accept up to 9 digits, then one `.` and up to 3 decimals. The other number fields
accept up to 9 digits and no `.`. An empty number field saves `0`.

If the vehicle's file changes outside _QGroundControl_ while the dialog is open, the dialog loads the new values and
discards your unsaved changes. If the file is removed, or the folder changes, the dialog closes and discards them.
