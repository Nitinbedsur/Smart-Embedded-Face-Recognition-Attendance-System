# Smart Embedded Face Recognition Attendance System

## Project Overview

The Smart Embedded Face Recognition Attendance System is an embedded systems and computer vision project designed to automate attendance recording using an ESP32-CAM and a Python-based face recognition application.

The ESP32-CAM captures images, while the Python application processes the images, detects faces and identifies registered individuals using a pre-trained face recognition model. Recognized attendance is recorded with date and time in Excel, with optional Google Sheets integration.

## Key Features

- Face detection and recognition using a Python application.
- ESP32-CAM-based image capture.
- Recognition of multiple registered faces.
- Automatic attendance recording with date and time.
- Excel attendance record management.
- Optional Google Sheets integration.
- PIR-based motion detection.
- Wireless buzzer activation through an auxiliary ESP32.
- OLED display for system status and recognition information.

## Hardware Components

- ESP32-CAM (AI-Thinker)
- Auxiliary ESP32 development board
- PIR motion sensor (HW416B)
- OLED display (SSD1306, 128×64)
- Buzzer
- CP2102 USB-to-Serial converter
- Power and connecting wires

## Software and Technologies

- Python
- OpenCV
- face_recognition library
- ESP32 Arduino framework
- C/C++
- Wi-Fi and UDP communication
- Excel and Google Sheets

## System Working Principle

1. The PIR sensor detects motion near the system.
2. The ESP32-CAM captures images and makes them available to the Python application over Wi-Fi.
3. The Python application detects faces and compares their encodings with registered face data.
4. Recognized individuals are identified by name.
5. Attendance is recorded with the corresponding date and time.
6. Attendance information and system status are displayed on the OLED.
7. The auxiliary ESP32 controls the buzzer based on motion detection signals received wirelessly.

## Project Structure

- `ESP32-CAM/` – ESP32-CAM firmware.
- `Python/` – Python application and face recognition processing.
- `Images/` – Hardware photographs and project screenshots.
- `Demonstration/` – Demonstration video links.

## Project Demonstrations

Demonstration videos are available in the [Demonstration folder](./Demonstration/README.md).

## Project Images

Hardware photographs, recognition screenshots and attendance records are available in the [Images folder](./Images/).

## Future Improvements

- Improve image capture and wireless communication reliability.
- Develop a dedicated PCB for the hardware.
- Improve system performance and recognition response time.
- Develop a more compact and integrated hardware prototype.

## Project Status

Individually developed engineering project – Prototype completed, with system integration and performance improvements ongoing.

## Development Responsibility

Individually handled the hardware integration, ESP32-CAM firmware development, Python-based face recognition application, wireless communication and attendance recording.

## Author

Electronics and Communication Engineering Student
