# Reminder Bot 🤖

A small desk robot that shows your reminders on an OLED face, tells the time,
counts down to deadlines, and can be driven from your phone.


![Reminder Bot and its web app](reminderbot_image/bot-and-app.jpeg)

| Notes on the bot | Drive from your phone |
|---|---|
| ![Bot showing a note](reminderbot_image/bot-note.jpeg) | ![Control tab](reminderbot_image/bot-control.jpeg) |





## How it works

```
Web app (phone)  ->  Firebase Realtime Database  ->  ESP32-C3 bot (OLED)
 add notes, voice        stores notes and routine      shows notes, clock,
 timer, control                                        battery, deadlines
```

## Features

**Bot (ESP32-C3)**
- Downloads notes from Firebase and shows them one per page
- Page menu with 3 buttons: NEXT, PREV, REFRESH (shown as 1/n, 2/n, ...)
- Clock and date from a DS1302 RTC that keeps time without Wi-Fi
- Due-date countdown: "in 3d", "TODAY!", "LATE 2d"
- Battery percentage and icon, read through a voltage divider
- OLED turns fully off after 30 minutes and wakes on a button press
- Hold-to-move driving over Wi-Fi, with an automatic safety stop

**Web app**
- Add notes by typing or by voice, with a due date and type (Reminder / Deadline)
- Notes grouped by Overdue, Today, Tomorrow, This week and so on
- Daily routine checklist, timer and alarms
- Drive controls for the bot
- Push notification setup (in progress)

## Hardware

| Part | Purpose |
|---|---|
| ESP32-C3 SuperMini | Controller |
| 0.96" SSD1306 OLED (I2C) | Face / display |
| DS1302 RTC + CR2032 | Real-time clock |
| TB6612FNG + 2x N20 motors | Driving |
| 3x push buttons | Page navigation |
| 1S Li-ion/LiPo + TP4056 | Power and charging |
| 2x equal resistors | Battery voltage divider |

## Pin map

| ESP32-C3 pin | Connected to |
|---|---|
| GPIO8 / GPIO9 | OLED SDA / SCL |
| GPIO0 / GPIO1 / GPIO2 | DS1302 RST / DAT / CLK |
| GPIO3 / GPIO10 | TB6612 AIN1 / AIN2 |
| GPIO20 / GPIO21 | TB6612 BIN1 / BIN2 |
| GPIO4 | Battery divider midpoint |
| GPIO7 / GPIO5 / GPIO6 | NEXT / PREV / REFRESH buttons |

Buttons connect between the GPIO pin and GND (internal pull-ups are used).
TB6612 STBY, PWMA and PWMB must be tied to 3V3.

## Setup

### 1. Firebase
1. Create a Firebase project with a **Realtime Database**.
2. Turn on **Authentication → Email/Password** and create two users: one for you and one for the bot.
3. Put your Firebase config in `index.html` and `firebase-messaging-sw.js`.
4. Set the database rules (see Security below).

### 2. Firmware
1. Install the Arduino IDE with ESP32 board support.
2. Install the libraries **U8g2**, **ArduinoJson (v6)** and **Rtc by Makuna**.
3. Copy `firmware/reminderbot/secrets.h.example` to `secrets.h` and fill in your 2.4 GHz Wi-Fi details, your Firebase web API key and the bot account's email and password.
4. Select the board **ESP32C3 Dev Module**, turn on **USB CDC On Boot**, and upload.
5. Open the Serial Monitor at 115200 baud. It shows the bot's IP address and "Bot signed in".

### 3. Web app
Deploy the repo to Vercel, keeping `index.html` and `firebase-messaging-sw.js` in the root folder.

## Security

- The web app requires an email and password sign-in.
- The bot signs in with its own account, which is **read-only**.
- Database rules allow only those two accounts, so strangers who find the database address get "Permission denied".

Example rules (replace the UIDs with your own from Firebase Authentication):

```json
{
  "rules": {
    ".read": false,
    ".write": false,
    "notes": {
      ".read": "auth.uid === 'YOUR_UID' || auth.uid === 'BOT_UID'",
      ".write": "auth.uid === 'YOUR_UID'"
    },
    "routine": {
      ".read": "auth.uid === 'YOUR_UID'",
      ".write": "auth.uid === 'YOUR_UID'"
    }
  }
}
```

Wi-Fi and bot credentials live in `secrets.h`, which is not uploaded to GitHub.
## Using the bot

| Button | Action |
|---|---|
| NEXT | Next page |
| PREV | Previous page |
| REFRESH | Reload notes from Firebase |

Any press while the screen is asleep only wakes it up.

## Note format
Notes added by voice may also include a `reminderTime` (for example `"09:30"`).
Notes are stored in Firebase like this:

```json
{
  "notes": {
    "-Nabc123": {
      "text": "Submit assignment",
      "dueDate": "2026-12-10",
      "type": "deadline"
    }
  }
}
```

`dueDate` must start with `YYYY-MM-DD`.

## Known limitations

- The web app's Control tab may be blocked by browsers when the site is served
  over HTTPS and the bot over HTTP. The bot's own page at `http://<bot-ip>/` always works.
- Motors run at full speed only.
- The clock is set from the compile time, not synced over the internet.
- Push notifications are not finished.

## Roadmap

- [ ] Sync the clock over NTP
- [ ] Speaker for spoken reminders
- [ ] 3D-printed body
- [x] Sign-in so only the owner can edit notes
- [ ] Speed control
