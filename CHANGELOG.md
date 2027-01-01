# Changelog

What changed in Essplode, newest first. It was called Cumpute until 1.0 Public Beta.

## 1.0 Public Beta 7

- Starting a machine breaks a pane of real glass, and stopping it puts the pane back together.
- Motion is more even: the machine's screen refresh now follows your Mac's display. Before, unlucky timing could hide up to a fifth of the pictures a
  program drew.
- Some 3D games run smoother in Windows 10 and 11: Slots & Daggers now mostly holds 60 frames per second. Install the guest tools again to get the
  new 3D driver.
- The mouse works right away when Windows asks for permission (Yes or No), and while a program runs as an administrator. It used to get stuck
  for about a second at a time. Install the guest tools again in a Windows you already have.
- The "Test Mode" text in the corner of Windows 10 and 11 can be hidden: open "Hide Test Mode Text" on the guest tools disc.
- A machine can use more cores than your Mac has performance cores (up to 8), as an experiment: Settings, "Allow more cores". Thanks to Szymon Kocot.
- Windows switches between programs with less work for your Mac's processor, which makes games a little faster.

## 1.0 Public Beta 6

- Essplode looks for a new version each time you open it, not just once a day.
- Windows programs and games that use a lot of memory need less of your Mac's processor: about 15% less for each picture in Slots & Daggers.
- Programs start much faster while Windows checks them for viruses: a game started through Steam is there after about 25 seconds instead of about two minutes.
- 3D games that refill big buffers for every picture need less of your Mac's processor: about 17% less again in Slots & Daggers. Install the guest tools again to get the new 3D driver.

## 1.0 Public Beta 5

- Windows no longer crashes or stops during setup on a Mac with an M3 Max. Thanks to chinyaev, who found the cause and fixed it.
- Many Unity games run faster, among them CloverPit and DREDGE.
- New Machine says so when a Windows Vista disc cannot start, instead of making a machine that stops at a startup error.

## 1.0 Public Beta 4

- OpenGL 3.3 in Windows 7, 10 and 11, drawn by the Mac's GPU, for 64-bit and 32-bit programs. In a Windows you already have, choose
  Install Guest Tools once more.
- 3D games pause much less when something is drawn for the first time: the Mac prepares new shaders about ten times faster.
- Dark rooms in some 3D games are lit as they should be, and films in Unity games such as Hollow Knight play instead of staying black. In a
  Windows you already have, choose Install Guest Tools once more.
- After an update, an app file that is still called Cumpute.app becomes Essplode.app, unless there is an Essplode.app next to it.
- On a Mac with an M4 or newer, 64-bit programs can use AVX, AVX2, FMA and F16C. Some newer games and programs need them. A machine
  suspended in an older version resumes without them and gets them the next time it starts.
- New Windows 10 and 11 machines get their power settings right: the installer set them too early, and Windows ignored them.
- Some games run faster, among them ArcticEggs and others made with Godot 4.
- Old programs that use the processor's x87 maths get the right remainder flags, errors and saved state. Thanks to Chedrian07.

## 1.0 Public Beta 3

- A new icon, and new lettering for the name in the app, in the install window and on the screen a machine shows when it starts.

## 1.0 Public Beta 2 (2026-12-29)

- Cumpute is now Essplode, with a new look: glass, a chrome star, and a pane that breaks when you start a machine. Your machines and
  settings stay as they are.
- Machines can be dragged to another place in the list, and Essplode remembers the order.
- Windows 7: the desktop fills the window at every size. Above 2048 pixels wide, part of it stayed black. Needs the new guest
  tools: choose Install Guest Tools once more.
- Windows Vista: the microphone records at its full level.
- 3D programs that run for hours no longer make Essplode use more and more memory.
- 3D programs that read back depth, or load it from memory, get the right values, stencil included.

## 1.0 Public Beta (2026-12-28)

- The first public version. [README.md](README.md) says what it does and which Macs it runs on, and
  [docs/USER-GUIDE.md](docs/USER-GUIDE.md) how to use it.
- Cumpute is open source, under the GNU General Public License, version 3. The license comes with the app.
