# ESP32-CAM Firmware

This folder contains the embedded firmware for the ESP32-CAM controller.

# ESP32-CAM Firmware

This folder contains the Arduino firmware developed for the ESP32-CAM module used in the Smart Embedded Face Recognition Attendance System.

## Main Functions
- Initializes and configures the ESP32-CAM camera.
- Captures images using the OV3660 camera module.
- Connects to the local Wi-Fi network.
- Provides HTTP endpoints for image capture and video streaming.
- Detects motion using the PIR sensor.
- Communicates motion status through wireless UDP messages.
- Updates the OLED display with system status and recognition information received from the Python application.

## Hardware Components
- AI-Thinker ESP32-CAM
- OV3660 Camera Module
- PIR Motion Sensor (HW416B)
- SSD1306 OLED Display (128×64)
- Auxiliary ESP32 for buzzer control

## Technologies Used
- Arduino IDE
- C/C++
- ESP32 Arduino Framework
- Wi-Fi
- HTTP
- UDP Communication
- I2C

## Main Source Code
`Smart_Attendance_ESP32CAM_OLED.ino`
