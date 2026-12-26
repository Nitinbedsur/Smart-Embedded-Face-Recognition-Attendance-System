from datetime import datetime
from pathlib import Path
import pickle
import threading
import time

import cv2
import face_recognition
import gspread
import numpy as np
import openpyxl
import requests
from urllib.parse import urlsplit
from oauth2client.service_account import ServiceAccountCredentials

# =========================================================
# 1. DEMO SETTINGS
# =========================================================
STREAM_URL = "http://10.172.101.160:81/stream"
_stream_parts = urlsplit(STREAM_URL)
OLED_UPDATE_URL = f"{_stream_parts.scheme}://{_stream_parts.hostname}/attendance"
OLED_UPDATE_INTERVAL_SECONDS = 1.0
BASE_DIR = Path(__file__).resolve().parent
ENCODINGS_FILE = BASE_DIR / "encodings.pickle"
EXCEL_FILE = BASE_DIR / "attendance_demo.xlsx"
CREDENTIALS_FILE = BASE_DIR / "credentials.json"
SHEET_NAME = "Attendance Demo"

RECOGNITION_TOLERANCE = 0.50
RECOGNITION_INTERVAL_SECONDS = 0.20
RESIZE_SCALE = 0.50
BOX_STALE_SECONDS = 3.0

# Confirmation/tracking settings
CONFIRMATION_CYCLES = 3
TRACK_MAX_MISSES = 4
TRACK_MATCH_DISTANCE = 180  # pixels in displayed/full-resolution frame
DEMO_COOLDOWN_SECONDS = 10

state_lock = threading.Lock()
latest_frame = None
latest_frame_id = 0
latest_face_boxes = []
latest_detection_time = 0.0
stop_event = threading.Event()

# =========================================================
# 2. LOAD KNOWN FACE ENCODINGS
# =========================================================
if not ENCODINGS_FILE.exists():
    raise FileNotFoundError(f"Missing {ENCODINGS_FILE.name}. Run encode_faces.py first.")

with open(ENCODINGS_FILE, "rb") as file:
    data = pickle.load(file)

known_encodings = data["encodings"]
known_names = data["names"]
if not known_encodings:
    raise ValueError("No face encodings found. Add photos to known_faces and run encode_faces.py.")

print(f"[INFO] Loaded {len(known_encodings)} known face encoding(s).")
print("[INFO] Known people:", sorted(set(known_names)))
print("[INFO] Demo mode: repeat entries allowed after cooldown.")

# =========================================================
# 3. OPTIONAL GOOGLE SHEETS CONNECTION
# =========================================================
sheet = None
try:
    if not CREDENTIALS_FILE.exists():
        raise FileNotFoundError("credentials.json was not found.")

    scopes = [
        "https://www.googleapis.com/auth/spreadsheets",
        "https://www.googleapis.com/auth/drive",
    ]
    credentials = ServiceAccountCredentials.from_json_keyfile_name(
        str(CREDENTIALS_FILE), scopes
    )
    client = gspread.authorize(credentials)
    spreadsheet = client.open(SHEET_NAME)
    sheet = spreadsheet.sheet1
    print(f"[INFO] Connected to Google spreadsheet: {SHEET_NAME}")
except Exception as error:
    print("[WARNING] Demo Google Sheet unavailable:", error)
    print("[INFO] Attendance will still be saved locally in Excel.")

# =========================================================
# 4. PREPARE EXCEL FILE AND ATTENDANCE LOGGER
# =========================================================
if not EXCEL_FILE.exists():
    workbook = openpyxl.Workbook()
    worksheet = workbook.active
    worksheet.title = "Demo Attendance"
    worksheet.append(["Name", "Date", "Time"])
    workbook.save(EXCEL_FILE)
    workbook.close()
    print(f"[INFO] Created {EXCEL_FILE.name}")

last_logged_at = {}
log_lock = threading.Lock()


def log_attendance(name):
    """Save a confirmed identity locally, then optionally to Google Sheets."""
    now_monotonic = time.monotonic()

    with log_lock:
        last_time = last_logged_at.get(name, 0.0)
        elapsed = now_monotonic - last_time
        if elapsed < DEMO_COOLDOWN_SECONDS:
            print(f"[DEMO] {name}: cooldown active ({DEMO_COOLDOWN_SECONDS - elapsed:.1f}s).")
            return

        now = datetime.now()
        attendance_date = now.strftime("%Y-%m-%d")
        attendance_time = now.strftime("%H:%M:%S")

        try:
            workbook = openpyxl.load_workbook(EXCEL_FILE)
            worksheet = workbook.active
            worksheet.append([name, attendance_date, attendance_time])
            workbook.save(EXCEL_FILE)
            workbook.close()
            print(f"[DEMO LOGGED EXCEL] {name} | {attendance_date} | {attendance_time}")
        except Exception as error:
            print("[ERROR] Could not save Excel attendance:", error)
            print(f"[TIP] Close {EXCEL_FILE.name} in Excel and try again.")
            return

        last_logged_at[name] = now_monotonic

        if sheet is not None:
            try:
                sheet.append_row(
                    [name, attendance_date, attendance_time],
                    value_input_option="USER_ENTERED",
                )
                print(f"[DEMO LOGGED GOOGLE SHEETS] {name} | {attendance_date} | {attendance_time}")
            except Exception as error:
                print("[WARNING] Google Sheets save failed:", error)


# =========================================================
# 5. FACE RECOGNITION
# =========================================================
def recognize_faces(frame):
    small_frame = cv2.resize(frame, (0, 0), fx=RESIZE_SCALE, fy=RESIZE_SCALE)
    rgb_small = cv2.cvtColor(small_frame, cv2.COLOR_BGR2RGB)

    face_locations = face_recognition.face_locations(rgb_small, model="hog")
    face_encodings = face_recognition.face_encodings(rgb_small, face_locations)

    scale_x = frame.shape[1] / small_frame.shape[1]
    scale_y = frame.shape[0] / small_frame.shape[0]
    results = []

    for (top, right, bottom, left), face_encoding in zip(face_locations, face_encodings):
        top = int(top * scale_y)
        bottom = int(bottom * scale_y)
        left = int(left * scale_x)
        right = int(right * scale_x)

        name = "Unknown"
        if len(known_encodings):
            distances = face_recognition.face_distance(known_encodings, face_encoding)
            best_index = int(np.argmin(distances))
            if float(distances[best_index]) <= RECOGNITION_TOLERANCE:
                name = known_names[best_index]

        results.append((top, right, bottom, left, name))

    return results


# =========================================================
# 6. TRACKING HELPERS
# =========================================================
tracks = {}
next_track_id = 1


def box_center(box):
    top, right, bottom, left = box
    return ((left + right) // 2, (top + bottom) // 2)


def associate_tracks(detections):
    """Associate current detections with existing tracks using center distance."""
    global next_track_id

    # Age existing tracks; matched tracks will reset this below.
    for track in tracks.values():
        track["misses"] += 1

    unmatched_detection_indices = set(range(len(detections)))
    unmatched_track_ids = set(tracks.keys())
    candidate_pairs = []

    for track_id, track in tracks.items():
        tx, ty = box_center(track["box"])
        for index, detection in enumerate(detections):
            dx, dy = box_center(detection[:4])
            distance = ((tx - dx) ** 2 + (ty - dy) ** 2) ** 0.5
            if distance <= TRACK_MATCH_DISTANCE:
                candidate_pairs.append((distance, track_id, index))

    # Greedy nearest-first association, with each track/detection used once.
    candidate_pairs.sort(key=lambda pair: pair[0])
    matched = []

    for distance, track_id, index in candidate_pairs:
        if track_id in unmatched_track_ids and index in unmatched_detection_indices:
            unmatched_track_ids.remove(track_id)
            unmatched_detection_indices.remove(index)
            matched.append((track_id, index))

    for track_id, index in matched:
        top, right, bottom, left, name = detections[index]
        track = tracks[track_id]
        track["box"] = (top, right, bottom, left)
        track["misses"] = 0

        if name == "Unknown":
            track["name"] = "Unknown"
            track["count"] = 0
            track["confirmed"] = False
        elif name == track["name"]:
            track["count"] += 1
        else:
            track["name"] = name
            track["count"] = 1
            track["confirmed"] = False

        if name != "Unknown" and track["count"] >= CONFIRMATION_CYCLES and not track["confirmed"]:
            track["confirmed"] = True
            print(f"[CONFIRMED] Track {track_id}: {name}")
            log_attendance(name)

    # New tracks for unmatched detections.
    for index in unmatched_detection_indices:
        top, right, bottom, left, name = detections[index]
        track_id = next_track_id
        next_track_id += 1
        tracks[track_id] = {
            "box": (top, right, bottom, left),
            "name": name,
            "count": 1 if name != "Unknown" else 0,
            "confirmed": False,
            "misses": 0,
        }

    # Remove tracks that have been absent for too many recognition cycles.
    for track_id in list(tracks.keys()):
        if tracks[track_id]["misses"] > TRACK_MAX_MISSES:
            del tracks[track_id]

    output = []
    for track_id, track in tracks.items():
        if track["misses"] != 0:
            continue
        top, right, bottom, left = track["box"]
        name = track["name"]
        if name == "Unknown":
            status = "UNKNOWN"
        elif track["confirmed"]:
            status = "CONFIRMED"
        else:
            status = "RECOGNIZING"
        output.append((top, right, bottom, left, name, status, track_id))

    return output


# =========================================================
# 7. CAMERA STREAM READER WITH RECONNECT
# =========================================================
def stream_reader():
    global latest_frame, latest_frame_id

    while not stop_event.is_set():
        buffer = bytearray()
        try:
            print("[CAMERA] Connecting...")
            with requests.get(STREAM_URL, stream=True, timeout=(5, 30)) as response:
                response.raise_for_status()
                print("[INFO] ESP32-CAM stream connected.")

                for chunk in response.iter_content(chunk_size=8192):
                    if stop_event.is_set():
                        return
                    if not chunk:
                        continue

                    buffer.extend(chunk)
                    if len(buffer) > 2_500_000:
                        buffer.clear()
                        continue

                    while True:
                        start = buffer.find(b"\xff\xd8")
                        if start == -1:
                            if len(buffer) > 2:
                                del buffer[:-2]
                            break

                        if start > 0:
                            del buffer[:start]

                        end = buffer.find(b"\xff\xd9", 2)
                        if end == -1:
                            break

                        jpeg = bytes(buffer[:end + 2])
                        del buffer[:end + 2]

                        frame = cv2.imdecode(
                            np.frombuffer(jpeg, dtype=np.uint8), cv2.IMREAD_COLOR
                        )
                        if frame is None:
                            continue

                        with state_lock:
                            latest_frame = frame
                            latest_frame_id += 1

        except Exception as error:
            if not stop_event.is_set():
                print("[CAMERA ERROR]", error)
                print("[CAMERA] Reconnecting in 2 seconds...")

        if not stop_event.is_set():
            time.sleep(2)


# =========================================================
# 8. RECOGNITION, TRACKING AND CONSISTENCY WORKER
# =========================================================
def recognition_worker():
    global latest_face_boxes, latest_detection_time

    last_processed_id = -1

    while not stop_event.is_set():
        with state_lock:
            frame_id = latest_frame_id
            frame = None if latest_frame is None else latest_frame.copy()

        if frame is None or frame_id == last_processed_id:
            time.sleep(0.02)
            continue

        last_processed_id = frame_id

        try:
            detected_faces = recognize_faces(frame)
            updated_boxes = associate_tracks(detected_faces)

            with state_lock:
                latest_face_boxes = updated_boxes
                latest_detection_time = time.monotonic()

        except Exception as error:
            print("[WARNING] Recognition worker error:", error)

        time.sleep(RECOGNITION_INTERVAL_SECONDS)


# =========================================================
# 9. DRAW TRACKED FACE BOXES
# =========================================================
def draw_face_boxes(frame, face_boxes):
    for top, right, bottom, left, name, status, track_id in face_boxes:
        if status == "UNKNOWN":
            label = "UNKNOWN"
            color = (0, 0, 255)       # Red
        elif status == "CONFIRMED":
            label = f"{name} - CONFIRMED"
            color = (0, 255, 0)       # Green
        else:
            label = f"{name} - RECOGNIZING"
            color = (0, 255, 255)     # Yellow

        cv2.rectangle(frame, (left, top), (right, bottom), color, 2)
        cv2.putText(
            frame,
            label,
            (left, max(top - 10, 25)),
            cv2.FONT_HERSHEY_SIMPLEX,
            0.65,
            color,
            2,
        )


# =========================================================
# 10. SEND MULTI-FACE RESULTS TO ESP32-CAM OLED
# =========================================================
def oled_sender():
    last_payload = None
    last_send_time = 0.0
    last_error_time = 0.0

    while not stop_event.is_set():
        now = time.monotonic()
        with state_lock:
            face_boxes = list(latest_face_boxes)
            detection_age = now - latest_detection_time

        # Do not keep showing stale faces after the camera/detector stops updating.
        if detection_age > BOX_STALE_SECONDS:
            face_boxes = []

        recognized = []
        unknown = 0
        total = len(face_boxes)

        for item in face_boxes:
            name, status = item[4], item[5]
            if status == "UNKNOWN":
                unknown += 1
            elif status == "CONFIRMED" and name not in recognized:
                recognized.append(name)

        # Protocol: recognized names separated by |, then unknown count, then total.
        payload = f"{'|'.join(recognized)}\n{unknown}\n{total}"

        # Send when results change, and periodically resend to recover after Wi-Fi reconnects.
        if payload != last_payload or now - last_send_time >= OLED_UPDATE_INTERVAL_SECONDS:
            try:
                response = requests.post(
                    OLED_UPDATE_URL,
                    data=payload.encode("utf-8"),
                    headers={"Content-Type": "text/plain"},
                    timeout=1.0,
                )
                response.raise_for_status()
                if payload != last_payload:
                    print(f"[OLED] Sent recognized={recognized}, unknown={unknown}, total={total}")
                last_payload = payload
                last_send_time = now
            except Exception as error:
                if now - last_error_time >= 10.0:
                    print("[OLED WARNING] Could not update ESP32-CAM display:", error)
                    last_error_time = now

        time.sleep(0.2)


# =========================================================
# 11. START THREADS AND DISPLAY VIDEO
# =========================================================
print("[INFO] Demo spreadsheet:", SHEET_NAME)
print("[INFO] Demo Excel file:", EXCEL_FILE.name)
print("[INFO] Connecting to ESP32-CAM:", STREAM_URL)
print("[INFO] Press Q in the video window to exit.")

WINDOW_NAME = "ESP32-CAM Attendance - DEMO MODE"
cv2.namedWindow(WINDOW_NAME, cv2.WINDOW_NORMAL)
cv2.resizeWindow(WINDOW_NAME, 640, 480)

reader_thread = threading.Thread(target=stream_reader, daemon=True)
worker_thread = threading.Thread(target=recognition_worker, daemon=True)
oled_thread = threading.Thread(target=oled_sender, daemon=True)
reader_thread.start()
worker_thread.start()
oled_thread.start()

try:
    while not stop_event.is_set():
        with state_lock:
            frame = None if latest_frame is None else latest_frame.copy()
            face_boxes = list(latest_face_boxes)
            detection_age = time.monotonic() - latest_detection_time

        if detection_age > BOX_STALE_SECONDS:
            face_boxes = []

        if frame is None:
            time.sleep(0.01)
            continue

        draw_face_boxes(frame, face_boxes)
        cv2.imshow(WINDOW_NAME, frame)
        if cv2.waitKey(1) & 0xFF == ord("q"):
            break

finally:
    stop_event.set()
    reader_thread.join(timeout=2)
    worker_thread.join(timeout=2)
    cv2.destroyAllWindows()
    print("[INFO] Demo video closed.")
