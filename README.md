# Toddler Talker

The idea i got was from another finished project that i saw on Facebook now everything in this repo is of my own creation I am not uploading someone else's work or did i copy it from anywhere other then my own workspace only the idea is new but not original. the body frame code and operational use are my own creation .. just to assure this. with help of coding modeling tools.. this is Monty-Unique'ly made

This is for any toddler learning to talk or late to talk or any child that is mute, speechless, or deaf to noise, to still grant audio communication with practice. 
the over all should end up being a plug and play use once done 

Ideal Materials needed:

RF-ID Reader/RF-ID stickers  
ESP32-S3 Super Mini  
2x Momentary Tactical slapper buttons
1x Momentary reset/enter Admin-setup Button
2x 18650 with protector  
USB-C li-ion 18650 charger


/*
  Toddler Talker - AS OF DEC 17 2026
     firmware v0.1 (DRAFT, not yet run on hardware)

  Target : ESP32-S3 (Arduino-ESP32 core 3.x)
  Parts  : PN532 (I2C), MAX98357A I2S amp + speaker, INMP441 I2S mic,
           3 buttons (YES, NO, recessed ADMIN)
  Board settings (Arduino IDE): ESP32S3 Dev Module, USB CDC On Boot = Enabled,
           Flash 4MB (QIO), PSRAM = QSPI PSRAM, Partition = "No OTA (2MB APP/2MB SPIFFS)"
  Libraries: Adafruit PN532 (+ Adafruit BusIO). ESP_I2S and LittleFS ship with the core.

  How it behaves
  - NORMAL: tap a tag -> speaks its word. YES button says "yes", NO button says "no".
  - ADMIN button (recessed) toggles LEARN mode.
  - LEARN: NO = next, YES = accept. Categories first, then words, then
    "add a word" and "back" at the end of every category.
      NO held 2 s  : go back one level (at the top level: leave learn mode)
      YES on word  : tap one or more stickers/cards -> they all play that word. YES = done.
      YES held 5 s : record your own voice for that word.
  - Record flow: prompt, beep, 2 s wait, beep, 3 s recording, playback.
      YES keeps it, NO re-records.
      YES after a SILENT recording: preset word -> back to default voice,
                                    custom word -> word removed.
  - Many tags can point at one word. A word's recording replaces the default for all of them.

  Files on the LittleFS partition
    /d/<slot>.wav   default voice for a preset slot (16 kHz, 16-bit, mono)
    /r/<slot>.wav   your recording (overrides default; custom words only have this)
    /p/<name>.wav   spoken prompts (see PROMPTS at the bottom)
    /tags.txt       "<UIDHEX> <slot>" per line
    /custom.txt     "<slot> <category>" per line
    /next.txt       next custom slot number (slot numbers are never reused)

  A missing clip is NOT fatal: it plays a short low beep and prints the path on Serial.
  That lets you test the whole flow before the voice files exist.
*/


  ******* A WORK IN PROGRESS ********
