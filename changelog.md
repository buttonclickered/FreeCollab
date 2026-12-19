## v0.4.0
- New collab levels: Collab > "New collab level" lets you name a level, give it a description and an optional password. It shows highlighted (blue, with a COLLAB tag) in your level list. Friends join with the name + password.
- Anyone in a collab level can change its name and description (Collab > Name / description). Everyone gets the change next time they join. The owner doesn't need to be online.
- Level settings (start speed, gamemode, background, colors...) are now copied to people who join a room.
- Fixed objects being doubled when you join or rejoin a room with your own level: your objects are now matched to the room's before anything is uploaded.
- Backups: a copy of the level is saved on your computer every couple of minutes, and right before other players' objects are merged into your level. Collab > Backups opens the folder.
- Note: passwords only make a room's code impossible to guess. Real roles (co-owner, editor, viewer) are not in yet.

## v0.3.2
- Fixed a crash when pressing Join: the popup is now closed a moment after the button press instead of during it.

## v0.3.1
- Only the person joining needs this version. If the room already has objects but the host is on an older version, you now get your own blank "Collab - <room>" level and the host's objects load into it, so your own level is never mixed in.
- Remote changes now wait while the editor pause menu is open (joining always happens from that menu), which should stop crashes right after joining.
- Remote objects are no longer built during the first few seconds after an editor opens, to avoid a crash while joining.
- More detailed logging, so a crash report shows the last object the mod touched.
- Pressing Join for a room you are already in does nothing.

## v0.3.0
- Updated for Geode v6 and Geometry Dash 2.2091.
- Joining a room from a different level now opens (or creates) a level with the room's level name and loads the host's objects into it. Your own level is saved and left untouched.
- Fixed a crash when someone edited or deleted an object you had selected. Remote changes now wait until you deselect it.
- Big levels now load faster when you join.
- Level names and other text with quotes or symbols no longer break syncing.
- Leaving a room now also stops it rejoining automatically next time.

## v0.2.0
- Real-time collaborative editing through rooms
- Collab button in the editor pause menu
