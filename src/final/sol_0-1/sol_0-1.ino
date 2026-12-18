#include <SPI.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <SD.h>
#include <FS.h>
#include "AudioTools.h"

#define FIRMWARE_TITLE "SOL"
#define FIRMWARE_VERSION "0.0.0"

/*
Menu tracking
*/
bool input_paused = false;
int cursor_position = 0;
int cursor_offset = 0;
int menu_size = 0;

/*
Cursor modes
*/
#define ARROW 0
#define HIGHLIGHT 1
#define BOUNCE 2

/*
Configuration
*/

#define DEBUG true
#define ROOT "/"
#define CONFIG "/settings.conf"
#define INPUT "/input.conf"
/*
Sleep intervals
*/
#define SLEEP_INT 60000UL    //ms until screen blanks
#define DSLEEP_INT 120000UL  //ms until deepsleep if nothing is playing
unsigned long start_sleep = 0;
unsigned long start_dsleep = 0;
unsigned long start = 0;

/*
Pin assignments to PCM5102A
*/
#define I2S_BCK_IO  1
#define I2S_LRCK_IO 3
#define I2S_DATA_IO 2

/*
Analog read values for input. Sensitivity is +- current value
*/
#define ANALOG_RESOLUTION 12
int UP = 3550;
int DOWN = 2700;
int SELECT = 3100;
int BACK = 4095;
int VOLUME_UP = 0;
int VOLUME_DOWN = 0;
int VOLUME_PAUSE = 0;
#define WAKE GPIO_NUM_0
#define BUTTONS 0 //analog 0
#define SENSITIVITY 150
#define BUTTON_TIME 100
/*
Pin assignments for SDCard connection and setup
Semaphore is used for SD usage during song playing
*/
SemaphoreHandle_t sd_mutex;
#define SCK 4
#define MISO 5
#define MOSI 6
#define CS 7
#define SD_SPI_HZ 20000000

/*
Font size and screen dimensions for a Wisevision SSD1306 display, 128x64
*/
#define CHAR_SIZE 1
#define CHAR_W (6 * CHAR_SIZE)
#define CHAR_H (8 * CHAR_SIZE)
#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);

/*
Maximum amount of songs and their character length to be loaded at once
*/

#define LIST_HEIGHT 1024
#define LIST_LENGTH 120 //may not be enough for paths
static char menu[LIST_HEIGHT][LIST_LENGTH] = {0};
static char on_screen_menu[SCREEN_HEIGHT / CHAR_H][LIST_LENGTH] = {0};
static char next_song[LIST_LENGTH] = {0};
/*
Audio buffer declaration for mono and stereo
*/
alignas(4) static uint8_t audio_buffer[8192];
alignas(4) static uint8_t mono_buffer[4096];

/*
User
*/

struct ConfigInfo {
  char working_directory[1024] = "/";
  char playing[128] = {0};
  int brightness = 2;
  int cursor_mode = ARROW;
  volatile uint8_t volume = 50;
};


/*
Misc
*/
uint8_t brightness_value = 0x7F;
SPIClass spi = SPIClass(FSPI);

struct Execute { //struct to relate names to executables
  const char *name;
  void (*call)(void);
};

/*
Audio Tracking
Using volatile for most up to date song status
*/

struct SongInfo {
  File file;
  char title[128];
  char path[256];
  uint32_t format = 1;
  uint32_t sample_rate = 44100;
  int byte_arrangement = 16;
  volatile bool paused = false;
  volatile bool active = false;
  volatile bool ended = false;
  volatile bool idle = true; //task is not touching I2S
  volatile uint32_t position = 0;
  volatile uint32_t size = 0;
  uint32_t byte_rate = 0;
  uint32_t duration = 0;
  uint32_t end_of_file = 0;
  uint32_t start_position = 0;
  uint16_t audio_channels = 2;
};

struct SongInfo Song;
struct ConfigInfo User;

/*
Hardware setup for audio
*/
I2SStream i2s;
AudioInfo info(Song.sample_rate, Song.audio_channels, Song.byte_arrangement);

/*
Compilier is complaining about declarations when it never did before
Im not sure why this is
*/

void freadlines(File file, char list[][LIST_LENGTH]);
void clear_menu_array(char array[][LIST_LENGTH], int size);
void custom_navigate(const char custom_menu[][LIST_LENGTH], int *custom_cursor, int *custom_offset, int input);
void recursive_directory_search(File directory, char queue_array[][LIST_LENGTH], int array_size, char path[LIST_LENGTH]);

void print(const char *text, int x = 0, int y = 0, int clr = 0) {
  if (clr) display.clearDisplay();
  display.setCursor(x * CHAR_W, y * CHAR_H);
  display.println(text);
}

int len(const char *string) {
  int i;
  for (i = 0; string[i] != '\0'; i++);
  return i;
}

void toggle_input() {
  input_paused = !input_paused;
}

void volume_up() {
  if (User.volume < 100) {
    User.volume++;
  }
}

void volume_down() {
  if (User.volume > 0) {
    User.volume--;
  }
}

/*
Audio Engine
*/

size_t convert_to_stereo_16(size_t *bytes_read, uint32_t bytes_to_read) {
  bytes_to_read = bytes_to_read & ~1U; //avoiding reading half a sample by rounding to even number if odd
  *bytes_read = Song.file.read(mono_buffer, bytes_to_read);
  size_t frame_count = *bytes_read / 2;
  int16_t *mono_samples = (int16_t *)mono_buffer;
  int16_t *stereo_samples = (int16_t *)audio_buffer;
  for (size_t frame = 0; frame < frame_count; frame++) {
    //Because stereo is read alternating L/R frames, we duplicate the same mono sample into the next stereo sample on the right side
    stereo_samples[2 * frame] = mono_samples[frame];
    stereo_samples[2 * frame + 1] = mono_samples[frame]; // right side
  }
  return frame_count * 4; //
}

size_t convert_to_stereo_24(size_t *bytes_read, uint32_t bytes_to_read) {
  bytes_to_read -= bytes_to_read % 3; //round to odd number this time, multiple of 3
  *bytes_read = Song.file.read(mono_buffer, bytes_to_read);
  size_t frame_count = *bytes_read / 3;
  uint8_t *mono_samples = (uint8_t *)mono_buffer;
  uint8_t *stereo_samples = (uint8_t *)audio_buffer;
  for (size_t frame = 0; frame < frame_count; frame++) {
    //Because stereo is read alternating L/R frames, we duplicate the same mono sample into the next stereo sample on the right side
    size_t mono_offset = frame * 3;
    size_t stereo_offset = frame * 6;
    //Left
    stereo_samples[stereo_offset] = mono_samples[mono_offset];
    stereo_samples[stereo_offset + 1] = mono_samples[mono_offset + 1];
    stereo_samples[stereo_offset + 2] = mono_samples[mono_offset + 2];
    //Right
    stereo_samples[stereo_offset + 3] = mono_samples[mono_offset];
    stereo_samples[stereo_offset + 4] = mono_samples[mono_offset + 1];
    stereo_samples[stereo_offset + 5] = mono_samples[mono_offset + 2];
  }
  return frame_count * 6; //stereo is double MONO DONT FORGET
}

size_t convert_to_stereo_32(size_t *bytes_read, uint32_t bytes_to_read) {
  bytes_to_read -= bytes_to_read % 8; //round to odd number this time, multiple of 3
  *bytes_read = Song.file.read(mono_buffer, bytes_to_read);
  size_t frame_count = *bytes_read / 4;
  uint32_t *mono_samples = (uint32_t *)mono_buffer;
  uint32_t *stereo_samples = (uint32_t *)audio_buffer;
  for (size_t frame = 0; frame < frame_count; frame++) {
    //Because stereo is read alternating L/R frames, we duplicate the same mono sample into the next stereo sample on the right side
    //Left
    stereo_samples[2 * frame] = mono_samples[frame];
    stereo_samples[2 * frame + 1] = mono_samples[frame];
  }
  return frame_count * 8; //
}

size_t convert_to_stereo_32_float(size_t *bytes_read, uint32_t bytes_to_read) {
  bytes_to_read -= bytes_to_read % 8; //round to odd number this time, multiple of 3
  *bytes_read = Song.file.read(mono_buffer, bytes_to_read);
  size_t frame_count = *bytes_read / 4;
  uint32_t *mono_samples = (uint32_t *)mono_buffer;
  uint32_t *stereo_samples = (uint32_t *)audio_buffer;
  for (size_t frame = 0; frame < frame_count; frame++) {
    //Because stereo is read alternating L/R frames, we duplicate the same mono sample into the next stereo sample on the right side
    //Left
    stereo_samples[2 * frame] = mono_samples[frame];
    stereo_samples[2 * frame + 1] = mono_samples[frame];
  }
  size_t stereo_bytes = frame_count * 8;
  convert_float_to_int32(stereo_bytes);
  return stereo_bytes;
}

void convert_float_to_int32(size_t stereo_bytes) {
  float *samples = (float *)audio_buffer;
  uint8_t *output = (uint8_t *)audio_buffer;

  size_t sample_count = stereo_bytes / 4;

  for (size_t i = 0; i < sample_count; i++) {
    float sample = samples[i];
    int32_t converted;

    if (sample != sample) {
      //not a number
      converted = 0;
    } else if (sample >= 1.0f) { //if it exceeds float bounds the max we can convert it too is the negative and positive limits of a signed 32 bit int
      converted = 2147483647;
    } else if (sample <= -1.0f) {
      converted = (-2147483647 - 1); //negative infinity
    } else {
      converted = (int32_t)(sample * 2147483647.0);
    }

    memcpy(&output[i * 4], &converted, 4);//i * 4 is scaling to the next 4 byte interval, the result is that starting byte
  }
}

void audio_task(void *) {
  while (1) {
    if (!Song.active || Song.paused) {
      Song.idle = true;
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }

    Song.idle = false;
    size_t bytes_read = 0;
    size_t stereo_bytes = 0;
    bool stopped = false;
    xSemaphoreTake(sd_mutex, portMAX_DELAY);

    if (!Song.active || !Song.file) {
      stopped = true;
      printf("AUDIO_TASK: Stopped\n");
    } else {
      uint32_t pos = Song.position;
      if (pos < Song.end_of_file) {
        uint32_t bytes_remaining = Song.end_of_file - pos;
        uint32_t bytes_to_read;
        if (bytes_remaining < sizeof(mono_buffer)) {
          bytes_to_read = bytes_remaining;
        } else {
          bytes_to_read = sizeof(mono_buffer);
        }
        if (!bytes_to_read) {
          bytes_read = 0;
        }
        if (Song.byte_arrangement == 16) {
          if (Song.audio_channels == 1) {
            stereo_bytes = convert_to_stereo_16(&bytes_read, bytes_to_read);
          } else { //Stereo
            bytes_to_read = bytes_to_read & ~3U; //round lowest 2 bits if odd
            bytes_read = Song.file.read(audio_buffer, bytes_to_read);
            stereo_bytes = bytes_read & ~3U;
          }
        } else if (Song.byte_arrangement == 24) {
          if (Song.audio_channels == 1) {
            stereo_bytes = convert_to_stereo_24(&bytes_read, bytes_to_read);
          } else { //Stereo
            bytes_to_read -= bytes_to_read % 6; //a stereo frame is DOUBLE THE SIZE of mono DO NOT FORGET
            bytes_read = Song.file.read(audio_buffer, bytes_to_read);
            stereo_bytes = bytes_read;
          }
        } else if (Song.byte_arrangement == 32) {
          if (Song.audio_channels == 1) {
            if (Song.format == 3) {
              stereo_bytes = convert_to_stereo_32_float(&bytes_read, bytes_to_read);
            } else {
              stereo_bytes = convert_to_stereo_32(&bytes_read, bytes_to_read);
            }
          } else { //Stereo
            bytes_to_read -= bytes_to_read % 8; //a stereo frame is DOUBLE THE SIZE of mono DO NOT FORGET
            bytes_read = Song.file.read(audio_buffer, bytes_to_read);
            stereo_bytes = bytes_read;
            if (Song.format == 3) {
              convert_float_to_int32(stereo_bytes);
            }
          }
        }
      }
    }
    xSemaphoreGive(sd_mutex);
    if (stopped) {
      continue;
    }
    if (stereo_bytes == 0) {
      printf("AUDIO_TASK: No data for I2S, ending song\n");

      Song.ended = true;
      Song.active = false;
      continue;
    }
    //volume adjustment
    /*int16_t *samples = (int16_t *)audio_buffer;
    size_t samples_count = stereo_bytes / sizeof(int16_t);
    float gain = User.volume / 100.0f;

    for (size_t i = 0; i < samples_count; i++) {
      samples[i] = (int16_t)(samples[i] * gain);
    }*/
  /* when 32bit is ready
    int32_t *samples = (int32_t *)audio_buffer;
    float gain = volume / 100.0f;
    
    for (size_t i = 0; i < push_i2s / 4; i++) {
      samples[i] = (int32_t)((double)samples[i] * gain);
    }
  */
    size_t written = i2s.write(audio_buffer, stereo_bytes);
    Song.position += bytes_read;

  }
}

void end_audio() {
  Song.active = false;
  Song.paused = false;
  unsigned long t = millis();
  while (!Song.idle && millis() - t < 500) vTaskDelay(pdMS_TO_TICKS(1));
  xSemaphoreTake(sd_mutex, portMAX_DELAY);
  if (Song.file) {
    Song.file.close();
  }
  xSemaphoreGive(sd_mutex);
}

/*
Audio Operations
*/

void print_song_info() {
  printf("PRINT_SONG_INFO: Name: %s\n%uHz\nBytes: %d\nChannels: %d\nFormat: %d\n", Song.title, Song.sample_rate, Song.byte_arrangement, Song.audio_channels, Song.format);
}

void set_song_path(const char *path) {
  strcpy(Song.path, path);
}

void set_song_title(const char *title) {
 int total_slashes = 0;
  for (int i = 0; title[i] != '\0'; i++) {
    if (title[i] == '/') {
      total_slashes++;
    }
  }
  int slashes = 0;
  int i;
  for (i = 0; title[i] != '\0'; i++) {
    if (title[i] == '/') {
      slashes++;
    }
    if (slashes == total_slashes) {
      break;
    }
  }
  int j = 0;
  for (j; title[i + j] != '\0'; j++) {
    Song.title[j] = title[i + j];
    if (Song.title[j] == '.') {
      break;
    }
  }
  Song.title[j] = '\0';
}

bool open_audio(const char *path) {
  Song.file = SD.open(path);
  if (!Song.file) {
    printf("OPEN_AUDIO: Failed to open %s", path);
    return false;
  }
  set_song_path(path);
  set_song_title(path);
  uint8_t header[12];
  uint8_t format[24];
  size_t bytes_read = Song.file.read(header, 12);
  
  if (bytes_read < 12) {
    printf("OPEN_AUDIO: Failed to read 12 bytes\n");
    return false; //invalid header, total file size < 12 bytes
  }
  if (memcmp(header, "RIFF", 4) != 0) {
    printf("OPEN_AUDIO: Invalid to chunkID\n");
    return false; //invalid ChunkID
  }
  if (memcmp(&header[8], "WAVE", 4) != 0) {
    printf("OPEN_AUDIO: Invalid to WaveID\n");
    return false; //invalid WaveID
  }
  bool found = false;
  uint8_t chunk_header[8];

  while (Song.file.position() + 8 <= Song.file.size()) {
      bytes_read = Song.file.read(chunk_header, 8);

      if (bytes_read != 8) {
        printf("OPEN_AUDIO: Failed to read 8 bytes\n");
        return false; //too small again
      }

      uint32_t chunk_size =
            (uint32_t)chunk_header[4]
          | ((uint32_t)chunk_header[5] << 8)
          | ((uint32_t)chunk_header[6] << 16)
          | ((uint32_t)chunk_header[7] << 24);

      if (chunk_size > Song.file.size() - Song.file.position()) {
          return false;
      }

      if (memcmp(chunk_header, "fmt ", 4) == 0) {

          if (chunk_size < 16) {
              return false;
          }
          bytes_read = Song.file.read(format, 16);
          if (bytes_read != 16) {
              return false;
          }
          found = true;
          break;
      }
      uint32_t skip_size = chunk_size;
      if (skip_size % 2 != 0) {
          skip_size++;
      }
      if (skip_size > Song.file.size() - Song.file.position()) {
          return false;
      }
      Song.file.seek(Song.file.position() + skip_size);
  }

  if (!found) {
      return false;
  }
  Song.format = 
      (uint32_t)format[0]
    | ((uint32_t)format[1] << 8);
  Song.audio_channels = 
      (uint32_t)format[2]
    | ((uint32_t)format[3] << 8);
  Song.sample_rate =
      (uint32_t)format[4]
    | ((uint32_t)format[5] << 8)
    | ((uint32_t)format[6] << 16)
    | ((uint32_t)format[7] << 24);
  Song.byte_arrangement = 
      (uint32_t)format[14]
    | ((uint32_t)format[15] << 8);

  uint8_t data[8];
  while (Song.file.position() + 8 <= Song.file.size()) {
    bytes_read = Song.file.read(data, 8);
    if (bytes_read != 8) {
      return false;
    }
    
    uint32_t chunk_size = 
    (uint32_t)data[4]
    | ((uint32_t)data[5] << 8)
    | ((uint32_t)data[6] << 16)
    | ((uint32_t)data[7] << 24);
    if (chunk_size > Song.file.size() - Song.file.position()) {
      return false;
    }
    if (memcmp(data, "data", 4) == 0) {
      Song.start_position = Song.file.position();
      Song.end_of_file = Song.start_position + chunk_size;
      break;
    }
    uint32_t skip_size = chunk_size;
    if (skip_size % 2 != 0) {
      skip_size++;
    }
    if (skip_size > Song.file.size() - Song.file.position()) {
          return false;
    }
    Song.file.seek(Song.file.position() + skip_size);
  }
  Song.file.seek(Song.start_position);
  Song.position = Song.start_position; //Redundant
  Song.byte_rate = Song.sample_rate * Song.audio_channels *(Song.byte_arrangement / 8);
  Song.duration = Song.size / Song.byte_rate;

  info = AudioInfo(Song.sample_rate, 2, Song.byte_arrangement); //audio channels are always stereo
  update_i2s_config();
  return true;
}

bool play(const char *path) {
  printf("PLAY: Stopping any current audio\n");
  end_audio();
  xSemaphoreTake(sd_mutex, portMAX_DELAY);
  printf("PLAY: Opening file\n");
  if (!open_audio(path)) {
    printf("PLAY: Audio failed to open\n");
    return false;
  }
  printf("PLAY: Printing song info\n");
  print_song_info();
  Song.active = true;
  Song.paused = false;
  Song.ended = false;
  queue_next_song("/queue.conf");
  xSemaphoreGive(sd_mutex);
  currently_playing();
  return true;
}

/*
Input operations
*/

void wait() {
  delay(100);
  while (get_input() == 0) {
    delay(10);
  }
  delay(100);
}

int get_input() {
  int value = analogRead(BUTTONS);
  //printf("GET_INPUT: %d\n", value);
  if (value > UP - SENSITIVITY && value < UP + SENSITIVITY) {
    return 1;
  } else if (value > DOWN - SENSITIVITY && value < DOWN + SENSITIVITY) {
    return -1;
  } else if (value > SELECT - SENSITIVITY && value < SELECT + SENSITIVITY) {
    return 3;
  } else if (value > BACK - SENSITIVITY && value < BACK + SENSITIVITY) {
    return 2;
  }
  return 0;
}

/*
Power
*/

void poweroff() {
  printf("POWEROFF: Powering off!\n");
  end_audio();
  display.clearDisplay();
  display.display();
  printf("POWEROFF: Screen cleared!\n");
  esp_deep_sleep_enable_gpio_wakeup(BIT(WAKE), ESP_GPIO_WAKEUP_GPIO_HIGH);
  printf("POWEROFF: Starting deep sleep.\n");
  esp_deep_sleep_start();
}

void sleepy(int full_sleep) {
  start_dsleep = millis();
  display.ssd1306_command(SSD1306_DISPLAYOFF);
  while (true) {
    if (get_input()) {
      break;
    }
    if (full_sleep && !Song.active && millis() - start_dsleep >= DSLEEP_INT) {
      poweroff();
    }
    delay(50);
  }
  display.ssd1306_command(SSD1306_DISPLAYON);
  delay(250);
  start_sleep = millis();
  if (full_sleep) {
    //draw menu here
  }
}

/*
Display
*/

void transition_menu() {
  int advance_interval = 16;
  for (int i = 0; i <= SCREEN_WIDTH; i += advance_interval) {
    if (i > 0) {
      display.fillRect(i - advance_interval, 0, advance_interval, SCREEN_HEIGHT, BLACK);
    }
    display.fillRect(i, 0, 1, SCREEN_HEIGHT, WHITE);
    display.display();
  }
  display.clearDisplay();

}

void display_menu(bool transition=true) {
  memset(on_screen_menu, 0, sizeof(on_screen_menu));
  if (!transition) {
    display.clearDisplay();
  } else {
    transition_menu();
  }
  int lines = SCREEN_HEIGHT / CHAR_H;
  for (int i = 0; i < lines && menu[i + cursor_offset][0] != '\0'; i++) {
    strcpy(on_screen_menu[i], menu[i + cursor_offset]);
  }
  for (int i = 0; i < lines; i++) {
    printf("DISPLAY_MENU: OFST%d INDX%d. %s\n", cursor_offset, i ,on_screen_menu[i]);
    display.setCursor(2 * CHAR_W, i *  CHAR_H);
    display.print(on_screen_menu[i]);
  }
  if (on_screen_menu[0][0] != '\0') {
    display.setCursor(0, cursor_position *  CHAR_H);
    if (User.cursor_mode == ARROW) {
      display.print(">");
    } else if (User.cursor_mode == HIGHLIGHT) {
      display.setTextColor(BLACK);
      display.fillRect(0, cursor_position * CHAR_H, (len(on_screen_menu[cursor_position]) * CHAR_W) + (2 * CHAR_H), CHAR_H, WHITE);//+2 for spaces
      display.printf("  %s", on_screen_menu[cursor_position]);
      display.setTextColor(WHITE);
    }
  }
  display.display();
}

void display_custom_menu(const char custom_menu[][LIST_LENGTH], int custom_cursor, int custom_offset, bool transition=true) {
  memset(on_screen_menu, 0, sizeof(on_screen_menu));
  if (!transition) {
    display.clearDisplay();
  } else {
    transition_menu();
  }
  int lines = SCREEN_HEIGHT / CHAR_H;
  printf("DISPLAY_CUSTOM_MENU: Populating on screen menu\n");
  for (int i = 0; i < lines && custom_menu[i + custom_offset][0] != '\0'; i++) {
    strcpy(on_screen_menu[i], custom_menu[i + custom_offset]);
  }
  for (int i = 0; i < lines; i++) {
    printf("DISPLAY_CUSTOM_MENU: OFST%d INDX%d. %s\n", custom_offset, i ,on_screen_menu[i]);
    display.setCursor(2 * CHAR_W, i *  CHAR_H);
    display.print(on_screen_menu[i]);
  }
  if (on_screen_menu[0][0] != '\0') {
    display.setCursor(0, custom_cursor *  CHAR_H);
    if (User.cursor_mode == ARROW) {
      display.print(">");
    } else if (User.cursor_mode == HIGHLIGHT) {
      display.setTextColor(BLACK);
      display.fillRect(0, custom_cursor * CHAR_H, (len(on_screen_menu[custom_cursor]) * CHAR_W) + (2 * CHAR_H), CHAR_H, WHITE);//+2 for spaces
      display.printf("  %s", on_screen_menu[custom_cursor]);
      display.setTextColor(WHITE);
    }
  }
  display.display();
}

/*
Filesystem
*/

void custom_menu_from_dir(const char *path, char new_menu[][LIST_LENGTH], bool set_array_to_null) {
  if (set_array_to_null) {
    memset(new_menu, 0, sizeof(new_menu));
  }
  xSemaphoreTake(sd_mutex, portMAX_DELAY);
  /*
  Removing trailing slash because SD library treats '/directory/' 
  as a file and '/directory' as a directory for some reason
  */
  File directory = SD.open(path);
  printf("CUSTOM_MENU_FROM_DIR: Listing %s\n", path);
  if (!directory.isDirectory()) {
    //wont open non-directory / files without extension
    if (directory) {
      printf("CUSTOM_MENU_FROM_DIR: Not a directory, movement DENIED!\n");
      directory.close();
    }
    printf("CUSTOM_MENU_FROM_DIR: File object does not exist and is not a directory\n");
    xSemaphoreGive(sd_mutex);
    return;
  }

  int pos = 0;

  File file = directory.openNextFile();
  while (file) {
    if (strstr(file.name(), ".conf")) {
      file.close();
      file = directory.openNextFile();
      continue;
    }
    printf("CUSTOM_MENU_FROM_DIR: Adding %s\n", file.name());
    strcpy(new_menu[pos], file.name());
    file.close();
    pos++;
    file = directory.openNextFile();
  }
  directory.close();
  if (new_menu[0][0] == '\0') {
    printf("CUSTOM_MENU_FROM_DIR: Menu not populated\n");
    xSemaphoreGive(sd_mutex);
    return;
  }
  xSemaphoreGive(sd_mutex);
}

void custom_menu_from_file(const char *path, char new_menu[][LIST_LENGTH]) { //new_menu needs to match the array size of freadlines
  memset(new_menu, 0, sizeof(new_menu));
  xSemaphoreTake(sd_mutex, portMAX_DELAY);
  /*
  Removing trailing slash because SD library treats '/directory/' 
  as a file and '/directory' as a directory for some reason
  */
  File file = SD.open(path);
  printf("CUSTOM_MENU_FROM_FILE: Listing %s\n", path);
  if (file.isDirectory()) {
    if (file) {
      printf("CUSTOM_MENU_FROM_FILE: This a directory, movement DENIED!\n");
      file.close();
    }
    printf("CUSTOM_MENU_FROM_FILE: File object does not exist and is a directory\n");
    xSemaphoreGive(sd_mutex);
    return;
  }
  freadlines(file, new_menu);
  if (new_menu[0][0] == '\0') {
    printf("CUSTOM_MENU_FROM_FILE: Menu not populated\n");
    print("Directory is empty", 0, 0, 1);
    wait();
    xSemaphoreGive(sd_mutex);
    return;
  }
  xSemaphoreGive(sd_mutex);
}

void add_entry(const char *name) {
  int line;
  int max_size = sizeof(menu) / LIST_LENGTH;
  for (line = 0; menu[line][0] != '\0'; line++);
  printf("ADD_ENTRY: Adding entry: %s\n", name);
  strcpy(menu[line], name);
  if (line > max_size) {
    printf("***WARNING*** ADD_ENTRY: EXCEEDED THE SIZE OF MENU ARRAY %d/%d\n", line, max_size);
    print("The amount of files", 0, 0, 1);
    print("in this dir exceeds", 0, 1, 0);
    print("the maximum that", 0, 2, 0);
    print("can be displayed.", 0, 3, 0);
    print("Please split into", 0, 4, 0);
    print("seperate folders.", 0, 5, 0);
    print("Entries will be", 0, 6, 0);
    print("reduced.", 0, 7 ,0);
    display.display();
    delay(100);
    wait();
    return;
  }
  printf("ADD_ENTRY: Added entry %d of %d\n", line, max_size);
}

void list_directory() {
  memset(menu, 0, sizeof(menu));
  xSemaphoreTake(sd_mutex, portMAX_DELAY);
  /*
  Removing trailing slash because SD library treats '/directory/' 
  as a file and '/directory' as a directory for some reason
  */
  char path[1024] = {0};
  int pos;
  for (pos = 0; User.working_directory[pos] != '\0'; pos++);
  strcpy(path, User.working_directory);
  if (pos > 1) {
    pos--;
    if (path[pos] == '/') {
      path[pos] = '\0';
    }
  }
  printf("LIST_DIRECTORY: Removed trailing slash %s\n", path);
  File directory = SD.open(path);
  printf("LIST_DIRECTORY: Listing %s\n", path);
  if (!directory.isDirectory()) {
    //wont open non-directory / files without extension
    if (directory) {
      printf("LIST_DIRECTORY: Not a directory, movement DENIED!\n");
      directory.close();
    }
    printf("LIST_DIRECTORY: File object does not exist and is not a directory\n");
    xSemaphoreGive(sd_mutex);
    update_working_directory("");
    list_directory();
    return;
  }
  menu_size = 0;
  File file = directory.openNextFile();
  while (file) {
    if (strstr(file.name(), ".conf")) {
      file.close();
      file = directory.openNextFile();
      continue;
    }
    char name[128];
    strcpy(name, file.name());
    file.close();
    add_entry(name);
    file = directory.openNextFile();
    menu_size++;
  }
  directory.close();
  if (menu[0][0] == '\0') {
    printf("LIST_DIRECTORY: Menu not populated\n");
    print("Directory is empty", 0, 0, 1);
    wait();
    xSemaphoreGive(sd_mutex);
    update_working_directory("");
    list_directory();
    return;
  }
  xSemaphoreGive(sd_mutex);
}

void update_working_directory(const char *name) {
  printf("UPDATE_WORKING_DIRECTORY: Updating working directory with %s\n", name);
  char directory[128] = {0};
  int i = 0;
  int pos;
  int total_slashes = 0;
  bool found = false;
  for (pos = 0; User.working_directory[pos] != '\0'; pos++) {
    if (User.working_directory[pos] == '/') {
      total_slashes++;
    }
  }
  printf("UPDATE_WORKING_DIRECTORY: Total slashes: %d\n", total_slashes);
  if (name[0] == '\0') {
    int slashes = 0;
    for (pos = 0; User.working_directory[pos] != '\0'; pos++) {
      directory[pos] = User.working_directory[pos];
      printf("UPDATE_WORKING_DIRECTORY: Backwards: %c\n", directory[pos]);
      if (directory[pos] == '/') {
        slashes++;
        printf("UPDATE_WORKING_DIRECTORY: Found slash!\n", directory[pos]);
        if (slashes == total_slashes - 1) {
          break;
        }
      }
    }
    printf("UPDATE_WORKING_DIRECTORY: size of wd %d\n", pos);

    if (pos > 1) {
      directory[pos] = '/';
    }
    directory[pos + 1] = '\0';
    printf("UPDATE_WORKING_DIRECTORY: Counted slashes: %d\nPost count: %s\n", slashes, directory);
    strcpy(User.working_directory, directory);
  } else {
    printf("UPDATE_WORKING_DIRECTORY: Extending working directory\n");
    for (pos = 0; User.working_directory[pos] != '\0'; pos++);
    /*if (pos > 1){
      if (User.working_directory[pos] != '/') {
        User.working_directory[pos] = '/';
        pos++;
      }
    }*/
    printf("UPDATE_WORKING_DIRECTORY: Size of WD %d\n", pos);
    
    for (i = 0; name[i] != '\0'; i++) {
      User.working_directory[pos + i] = name[i];
    }
    printf("UPDATE_WORKING_DIRECTORY: New slash position %d\n", pos + i + 1);
    User.working_directory[pos + i] = '/';
    User.working_directory[pos + i + 1] = '\0';
    //User.working_directory[pos + i] = '\0';
    printf("UPDATE_WORKING_DIRECTORY: Dir check: %s\n", User.working_directory);

  }
}

void make_folder(const char *path, const char *label) {
  display.clearDisplay();
  printf("MAKE_FOLDER: Making dir at %s\n", path);
  if (SD.mkdir(path)) {
    print("Created:", 0, 0, 0);
  } else {
    print("Failed to make:", 0, 0, 0);
  }
  print(label, 0, 1, 0);
  display.display();
  delay(200);
}

void touch(const char *path, const char *label) {
  display.clearDisplay();
  printf("TOUCH: Making file at %s\n", path);
  File file = SD.open(path, "w");
  if (!file) {
    print("Failed creating:", 0, 0, 1);
    print(label, 0, 1, 0);
  }
  file.close();
  print("Created:", 0, 0, 1);
  print(label, 0, 1, 0);
  display.display();
  delay(200);
}


/*
User functions
*/

void volume_menu() {
  int old_volume = User.volume;
  print("Up/Down for volume", 0, 0, 1);
  print("Adjustment", 0, 1, 0);
  print("Right/Left for", 0, 2, 0);
  print("Save/Exit", 0,3 ,0);
  display.setCursor(SCREEN_WIDTH / 2, 5 * CHAR_H);
  display.printf("%d", User.volume);
  display.display();
  toggle_input();
  while (1) {
    int inp = input();
    if (!inp) {
      continue;
    }
    display.setTextColor(BLACK);
    display.setCursor(SCREEN_WIDTH / 2, 5 * CHAR_H);
    display.printf("%d", User.volume);

    if (inp == 3) {
      break;
    } else if (inp == 2) {
      display.setTextColor(WHITE);
      User.volume = old_volume;
      print("Changes not saved", 0, 0, 1);
      display.display();
      delay(300);
      toggle_input();
      return;
    } else if (inp == 1) {
      volume_up();
    } else if (inp == -1) {
      volume_down();
    }
    display.setTextColor(WHITE);
    display.setCursor(SCREEN_WIDTH / 2, 5 * CHAR_H);
    display.printf("%d", User.volume);
    display.display();
  }
  display.setTextColor(WHITE);
  print("Changes saved.", 0, 0, 1);
  display.display();
  delay(200);
  write_config();
  toggle_input();
}

void create_playlist_wrapper() {
  if (!create_playlist()){ 
    print("Playlist not created", 0, 0, 1);
    display.display();
    delay(100);
    wait();
  }
}

bool create_playlist() {
  int name_pos = 0;
  char name[22] = {0};

  static const char alphabet[] = {
    'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M',
    'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z', '<', '\0'
  };
  int pos = 0;
  print("Create a new playlist", 0, 0, 1);
  print("Up select, Down cont.", 0, 2, 0);
  print("Limited to 21 char.", 0, 3 ,0);
  print("(Enter none to ret.)", 0, 4 ,0);
  print("Input name:", 0, 5, 0);
  display.setCursor((SCREEN_WIDTH / 2), 7 * CHAR_H);
  display.printf("%c", alphabet[pos]);
  if (pos > 0) {
    display.setCursor((SCREEN_WIDTH / 2) - 2 * CHAR_W, 7 * CHAR_H);
    display.printf("%c", alphabet[pos - 1]);
  }
  if (alphabet[pos + 1] != '\0') {
    display.setCursor((SCREEN_WIDTH / 2) + 2 * CHAR_W, 7 * CHAR_H);
    display.printf("%c", alphabet[pos + 1]);
  }
  display.display();
  toggle_input();
  while (1) {
    int inp = input();
    if (!inp) {
      continue;
    }
    display.setTextColor(BLACK);
    display.setCursor((SCREEN_WIDTH / 2), 7 * CHAR_H);
    display.printf("%c", alphabet[pos]);
    if (alphabet[pos + 1] != '\0') {
      display.setCursor((SCREEN_WIDTH / 2) + 2 * CHAR_W, 7 * CHAR_H);
      display.printf("%c", alphabet[pos + 1]);
    }    
    if (pos > 0) {
      display.setCursor((SCREEN_WIDTH / 2) - 2 * CHAR_W, 7 * CHAR_H);
      display.printf("%c", alphabet[pos - 1]);
    }
    display.setTextColor(WHITE);

    if (inp == 3) {
      if (alphabet[pos + 1] !='\0') {
        pos++;
      }
    } else if (inp == 2) {
      if (pos > 0) {
        pos--;
      }
    } else if (inp == 1) {
      if (name_pos >= 21) {
        continue;
      }
      if (name[0]) {
        display.setTextColor(BLACK);
        display.setCursor(0, 6 * CHAR_H);
        display.println(name);
      }
      if (alphabet[pos] == '<') {
        if (name_pos > 0) {
          //display.setTextColor(BLACK);
          //display.printf("%s", name); //make sure it erases
          name_pos--;
          name[name_pos] = '\0';
        }
      } else {
        name[name_pos++] = alphabet[pos];
        name[name_pos] = '\0';
      }
      display.setTextColor(WHITE);
      display.setCursor(0, 6 * CHAR_H);
      display.println(name);
    } else if (inp == -1) {
      if (!name[0]) {
        print("Exiting..", 0, 0, 1);
        delay(500);
        toggle_input();
        return false;
      }
      print("Saving playlist..", 0, 0, 1);
      display.display();
      delay(100);
      char path[128] = {0};
      name[name_pos] = '\0';
      sprintf(path, "/Play/Playlist/%s", name);
      xSemaphoreTake(sd_mutex, portMAX_DELAY);
      File playlist = SD.open(path, "w");
      playlist.printf("");
      playlist.close();
      xSemaphoreGive(sd_mutex);
      delay(100);
      print("You can now add", 0, 0, 1);
      print("songs to this", 0, 1, 0);
      print("playlist.", 0, 2, 0);
      print("Enter to cont.", 0, 4, 0);
      display.display();
      wait();
      toggle_input();
      return true;
    }
    if (pos > 0) {
      display.setCursor((SCREEN_WIDTH / 2) - 2 * CHAR_W, 7 * CHAR_H);
      display.printf("%c", alphabet[pos - 1]);
    }
    if (alphabet[pos + 1] != '\0') {
      display.setCursor((SCREEN_WIDTH / 2) + 2 * CHAR_W, 7 * CHAR_H);
      display.printf("%c", alphabet[pos + 1]);
    }
    display.setCursor((SCREEN_WIDTH / 2), 7 * CHAR_H);
    display.printf("%c", alphabet[pos]);
    display.display();
  }
}

void add_to_playlist() {
  if (!print_big_daddy_alloc(256 * LIST_LENGTH)) {  
    return;
  }
  char (*playlist_menu)[LIST_LENGTH] = (char (*)[LIST_LENGTH])malloc(256 * LIST_LENGTH); //allocate to heap
  clear_menu_array(playlist_menu, 256 * LIST_LENGTH);
  char selected_playlist[128];
  custom_menu_from_dir("/Play/Playlist", playlist_menu, true);
  printf("ADD_TO_PLAYLIST: Created custom menu\n");
  if (playlist_menu[0][0] == '\0') {
    printf("ADD_TO_PLAYLIST: Playlist menu is empty\n");
    print("No playlists found", 0, 0, 1);
    print("Creating new playlist", 0, 1, 0);
    print("Enter to cont.", 0, 3, 0);
    display.display();
    delay(100);
    wait();
    if (!create_playlist()) {
      print("No playlist created", 0, 0, 1);
      print("Returning..", 0, 1, 0);
      display.display();
      delay(1000);
    }
  }
  int pos = 0;
  int offset = 0;
  display_custom_menu(playlist_menu, offset, pos);
  while (1) {
    int inp = input();
    if (inp == -1 || inp == 1) {
      custom_navigate(playlist_menu, &pos, &offset, inp);
    } else if (inp == 3) {
      printf("ADD_TO_PLAYLIST: Selected playlist\n");
      sprintf(selected_playlist, "/Play/Playlist/%s", playlist_menu[pos]);
      break;
    } else if (inp == 2) {
      return;
    }
  }
  xSemaphoreTake(sd_mutex, portMAX_DELAY);
  File playlist = SD.open(selected_playlist, "a");
  printf("ADD_TO_PLAYLIST: Opened playlist file\n");
  if (!playlist) {
    printf("ADD_TO_PLAYLIST: Playlist file not found at %s\n", selected_playlist);
    print("FOF", 0, 0, 1);
    playlist.close();
    xSemaphoreGive(sd_mutex);
    return;
  }
  playlist.println(Song.path);
  printf("ADD_TO_PLAYLIST: Added song to file line\n");
  playlist.close();
  printf("ADD_TO_PLAYLIST: Playlist closed\n");
  xSemaphoreGive(sd_mutex);
  free(playlist_menu);
  printf("ADD_TO_PLAYLIST: Playlist menu free'd\n");

}

void delete_playlist() {
  if (!print_big_daddy_alloc(256 * LIST_LENGTH)) {
    return;
  }
  char (*playlist_menu)[LIST_LENGTH] = (char (*)[LIST_LENGTH])malloc(256 * LIST_LENGTH); //allocate to heap
  clear_menu_array(playlist_menu, 256 * LIST_LENGTH);
  char selected_playlist[128];
  custom_menu_from_dir("/Play/Playlist", playlist_menu, true);
  if (playlist_menu[0][0] == '\0') {
    printf("DELETE_PLAYLIST: Playlist menu is empty\n");
    print("No playlists found", 0, 0, 1);
    print("Enter to cont.", 0, 2, 0);
    free(playlist_menu);
    display.display();
    delay(100);
    wait();
    return;
  }
  int pos = 0;
  int offset = 0;
  printf("Displaying custom menu\n");
  display_custom_menu(playlist_menu, pos, offset);
  while (1) {
    int inp = input();
    if (inp == -1 || inp == 1) {
      printf("Navigating\n");
      custom_navigate(playlist_menu, &pos, &offset, inp);
    } else if (inp == 3) {
      printf("DELTE_PLAYLIST: Selected %s", playlist_menu[pos]);
      sprintf(selected_playlist, "/Play/Playlist/%s", playlist_menu[pos]);
      break;
    } else if (inp == 2) {
      return;
    }
  }
  xSemaphoreTake(sd_mutex, portMAX_DELAY);
  if (!SD.remove(selected_playlist)) {
    printf("Playlist file not found at %s\n", selected_playlist);
    print("FOF", 0, 0, 1);
    display.display();
    xSemaphoreGive(sd_mutex);
    free(playlist_menu);
    return;
  }
  xSemaphoreGive(sd_mutex);
  free(playlist_menu);

}

void debug_song() {
  printf("DEBUG_SONG: Paused %d; Active %d; Ended %d; Idle %d; Size %u;\n", Song.paused, Song.active, Song.ended, Song.idle, Song.size);
}

void pause_song() {
  Song.paused = !Song.paused;
}

void currently_playing() {
  if (!Song.active) {
    print("Nothing playing", 0, 0, 1);
    display.display();
    wait();
    start_sleep = millis();
    return;
  }
  debug_song();
  uint32_t previous_second = -1;
  uint32_t current_duration = 0;
  toggle_input();
  while (Song.active) {
    int val = input();
    if (val == 2) {
      toggle_input();
      return;
    } else if (val == -1) {
      char actions[32][LIST_LENGTH] = {"Add to Playlist", "Add to queue", "Add to next up", "Delete file"};
      int pos = 0;
      int offset = 0;
      display_custom_menu(actions, pos, offset);
      while (1) {
        int inp = input();
        if (inp == -1 || inp == 1) {
          custom_navigate(actions, &pos, &offset, inp);
        } else if (inp == 3) {
          break;
        } else if (inp == 2) {
          pos = -1;
          break;
        }
      }
      if (pos != -1) {
        printf("CURRENTLY_PLAYING: Executing %s\n", actions[pos]);
        execute(actions[pos]);
      }
    }
    current_duration = Song.position / Song.byte_rate;
    if (previous_second != current_duration) {
      print(Song.title, 0, 0, 1);
      print("Status: Playing", 0, 1, 0);
      if (Song.paused) {
        print(Song.title, 0, 0, 1);
        print("Status: Paused", 0, 1, 0);
      }
      display.setCursor(0, 2 *  CHAR_H);
      previous_second = current_duration;
      uint32_t hour = (current_duration / 60) / 60;
      uint32_t minute = (current_duration / 60) - (hour * 60);
      uint32_t second = current_duration - (minute * 60);

      display.printf("%u:%u:%u", hour, minute, second);
      display.display();
    }
  }
  printf("CURRENTLY_PLAYING: Song finished\n");
  printf("CURRENTLY_PLAYING: Playing next in queue\n");
  play(next_song);
}

void reset_menu() {
  printf("RESET_MENU: Resetting menus\n");
  print("Resetting menu", 0, 0, 1);
  print("please make sure you", 0, 1, 0);
  print("have formatted this", 0, 2, 0);
  print("card in FAT32", 0, 3, 0);
  print("Otherwise, poweroff", 0, 4, 0);
  print("Press to cont.", 0, 6, 0);
  display.display();
  delay(200);
  wait();
  static const char *dirs[] = {
    "/Play", "/Settings", "/Play/Library", "/Play/Playlist"
  };
  char path[128];
  xSemaphoreTake(sd_mutex, portMAX_DELAY);
  for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
    snprintf(path, sizeof(path), "%s", dirs[i]);
    make_folder(path, dirs[i]);
 }
  xSemaphoreGive(sd_mutex);

   static const char *files[] = {
    "/Power Off", 
    "/Play/Shuffle", "/Play/Create Playlist", "/Play/Delete Playlist",
    "/Settings/Hardware Info", "/Settings/Volume", "/Settings/Reset Menu", "/Settings/Reset Settings", "/Settings/Reset All", "/Settings/Restart"
  };
  memset(path, 0, sizeof(path));
  xSemaphoreTake(sd_mutex, portMAX_DELAY);
  for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
    snprintf(path, sizeof(path), "%s", files[i]);
    touch(path, files[i]);
 }
  xSemaphoreGive(sd_mutex);
  write_config();

}

void reset_settings() {
  print("Clearing settings", 0, 0, 1);
  print("Restarting after.", 0, 1, 0);
  print("Press to cont.", 0, 2, 0);
  display.display();
  delay(500);
  wait();
  xSemaphoreTake(sd_mutex, portMAX_DELAY);
  if (!SD.remove("/settings.conf")) {
    print("Failed to remove", 0, 0, 1);
    print("/settings.conf", 0, 1, 0);
    display.display();
    delay(500);
    wait();
  }
  
  if (!SD.remove("/input.conf")) {
    print("Failed to remove", 0, 0, 1);
    print("/settings.conf", 0, 1, 0);
    display.display();
    delay(500);
    wait();
  }
  xSemaphoreGive(sd_mutex);
  restart();
}

void reset_all() {
  reset_menu();
  reset_settings();
}

void restart() {
  printf("Restarting device\n");
  print("Restarting..", 0, 0, 1);
  display.display();
  delay(200);
  display.clearDisplay();
  display.display();
  delay(100);
  ESP.restart();
}

void hardware_info() {
  uint64_t total_space = SD.cardSize() / (1024 * 1024);
  uint64_t used_space = SD.usedBytes() / (1024 * 1024);
  uint64_t free_space = total_space - used_space;
  display.clearDisplay();
  display.setCursor(0, 0);
  display.printf("FW: %s-%s", FIRMWARE_TITLE, FIRMWARE_VERSION);
  display.setCursor(0, 1 * CHAR_H);
  display.printf("SD Card:");
  display.setCursor(0, 2 * CHAR_H);
  display.printf("Total: %lluMB", total_space);
  display.setCursor(0, 3 * CHAR_H);
  display.printf("Used: %lluMB", used_space);
  display.setCursor(0, 4 * CHAR_H);
  display.printf("Free: %lluMB", free_space);
  print("(1) Press to cont.", 0, 7, 0);
  display.display();
  wait();
  display.clearDisplay();

  display.setCursor(0, 0);
  display.printf("CPU Model: %s", ESP.getChipModel());
  display.setCursor(0, 1 * CHAR_H);
  display.printf("CPU Core Count: %d", ESP.getChipCores());
  display.setCursor(0, 2 * CHAR_H);
  display.printf("CPU Freq: %uMhz", ESP.getCpuFreqMHz());
  print("(2) Press to cont.", 0, 7, 0);
  display.display();
  wait();
  display.clearDisplay();

  display.setCursor(0, 0);
  display.printf("Memory total: %uKB", ESP.getHeapSize() / 1024);
  display.setCursor(0, 1 * CHAR_H);
  display.printf("Memory used: %uKB", (ESP.getHeapSize() - ESP.getFreeHeap()) / 1024);
  display.setCursor(0, 2 * CHAR_H);
  display.printf("Memory free: %uKB", ESP.getFreeHeap() / 1024);
  display.setCursor(0, 3 * CHAR_H);
  display.printf("Largest block: %uKB", ESP.getMaxAllocHeap() / 1024);
  print("(3) Press to cont.", 0, 7, 0);
  display.display();
  wait();
  display.clearDisplay();

  display.setCursor(0, 0);
  display.printf("Flash total: %uKB", ESP.getFlashChipSize() / 1024);
  display.setCursor(0, 1 * CHAR_H);
  display.printf("Flash free: %uKB", ESP.getFreeSketchSpace());
  print("(4) Press to exit.", 0, 7, 0);
  display.display();
  wait();  

}

/*
Utility
*/

// PROTOTYPING //
void copy_to(File file, const char path[LIST_LENGTH]) {
  printf("COPY_TO: Copying %s to %s\n", file.name(), path);
  char file_buffer[2048];
  int bytes_read = 0;
  char bytes_to_display[22];
  char name[LIST_LENGTH];

  sprintf(name, "%s/%s", path, file.name());
  printf("COPY_TO: New file %s\n", name);
  File new_file = SD.open(name, FILE_WRITE);
  sprintf(bytes_to_display, "%dKB", bytes_read / 1024);
  while (bytes_read = file.readBytes(file_buffer, sizeof(file_buffer)) >= 0) {
    printf("COPY_TO: %s written\n", bytes_read);
    print("Copying:", 0, 0, 1);
    print(file.name(), 0, 1, 0);
    print("Bytes written:", 0, 3 ,0);
    print(bytes_to_display, 0, 4 ,0);
    display.display();
    display.setTextColor(BLACK);
    print(bytes_to_display, 0, 4 ,0);
    display.setTextColor(WHITE);
    //new_file.write((uint_8) file_buffer);
  }
  new_file.close();
  printf("COPY_TO: File copied.\n");
}

void split_directory(const char path[LIST_LENGTH], const char new_path[LIST_LENGTH]) {
  File directory = SD.open(path);
  while (1) {
    File entry = directory.openNextFile();
    if (!entry) {
      entry.close();
      break;
    }
    if (strstr(entry.name(), ".wav")) {
      printf("SPLIT_DIRECTORY: Copying %s to queue array\n", new_path);
      copy_to(entry, new_path);
    }
  }
  directory.close();
}

void move_file() {

}

void move_directory() {

}

bool search_for(char *path, char *name, char *return_path) {
  File directory = SD.open(path);
  if (!directory) {
    printf("SEARCH_FOR: File not found?\n");
    directory.close();
    return false;
  }
  int dir_size = 0;
  printf("SEARCH_FOR: Searching %s\n", path);
  File entry;
  char new_path[LIST_LENGTH];
  while (1) {
    entry = directory.openNextFile();
    if (!entry) {
      printf("SEARCH_FOR: Nothing to search\n");
      entry.close();
      break;
    }
    if (!strcmp("/", path)) {
      // avoid '//'
      sprintf(new_path, "/%s", entry.name());
    } else {
      sprintf(new_path, "%s/%s", path, entry.name());
    }
    if (entry.isDirectory()) {
      printf("SEARCH_FOR: Directory found at %s\n", entry.name());
      search_for(new_path, name, return_path);
      dir_size++;
    } else if (strstr(entry.name(), name)){
      strcpy(return_path, new_path);
      return true;
    }
  }
  directory.close();
  return false;
}
// PROTOTYPING //


bool path_length_check(char path[LIST_LENGTH]) {
  File directory = SD.open(path);
  if (!directory) {
    printf("PATH_LENGTH_CHECK: File not found?\n");
    directory.close();
    return false;
  }
  printf("PATH_LENGTH_CHECK: Searching %s\n", path);
  int char_size = 0;
  File entry;
  char new_path[LIST_LENGTH];
  char name[LIST_LENGTH];
  while (1) {
    entry = directory.openNextFile();
    if (!entry) {
      printf("PATH_LENGTH_CHECK: Nothing to search\n");
      entry.close();
      break;
    }

    strcpy(name, entry.name());
    int final_size = sizeof(name) + sizeof(path) > LIST_LENGTH;
    if (final_size > LIST_LENGTH) {
      break;
    }
    if (!strcmp("/", path)) {
      // avoid '//'
      sprintf(new_path, "/%s", name);
    } else {
      sprintf(new_path, "%s/%s", path, name);
    }
    if (entry.isDirectory()) {
      printf("PATH_LENGTH_CHECK: Directory found at %s\n", name);
      path_length_check(new_path);
    }
  }
  char char_size_string[64];
  sprintf(char_size_string, "Dir size: %d", final_size);
  printf("PATH_LENGTH_CHECK: Size of %s is %d/%d\n", name, final_size, LIST_LENGTH);
  if (final_size > LIST_LENGTH) {
    printf("***WARNING*** PATH_LENGTH_CHECK: PATH LENGTH IS LARGER THAN WHAT THE MENU ARRAY CAN HOLD\n");
    print("Found a path", 0, 0, 1);
    print("that is too long", 0, 1, 0);
    print("to be accessed.", 0, 2, 0);
    print("You can fix", 0, 3, 0);
    print("this by moving", 0, 4, 0);
    print("files closer to '/'", 0, 5, 0);
    print(name, 0, 6, 0);
    print(final_size, 0, 7, 0);
    display.display();
    wait();
    directory.close();
    return false;
  }
  directory.close();
  return true;
}

bool verify_directory_bounds(char path[LIST_LENGTH]) {
  File directory = SD.open(path);
  if (!directory) {
    printf("VERIFY_DIRECTORY_BOUNDS: File not found?\n");
    directory.close();
    return false;
  }
  int dir_size = 0;
  printf("VERIFY_DIRECTORY_BOUNDS: Searching %s\n", path);
  File entry;
  char new_path[LIST_LENGTH];
  while (1) {
    entry = directory.openNextFile();
    if (!entry) {
      printf("VERIFY_DIRECTORY_BOUNDS: Nothing to search\n");
      entry.close();
      break;
    }
    if (!strcmp("/", path)) {
      // avoid '//'
      sprintf(new_path, "/%s", entry.name());
    } else {
      sprintf(new_path, "%s/%s", path, entry.name());
    }
    if (entry.isDirectory()) {
      printf("VERIFY_DIRECTORY_BOUNDS: Directory found at %s\n", entry.name());
      verify_directory_bounds(new_path);
      dir_size++;
    } else {
      dir_size++;
    }
  }
  char dir_size_string[64];
  sprintf(dir_size_string, "Dir size: %d", dir_size);
  printf("DIRECTORY_SIZE_CHECK: Size of %s is %d/%d\n", directory.name(), dir_size, LIST_HEIGHT);
  if (dir_size > LIST_HEIGHT) {
    printf("***WARNING*** DIRECTORY_SIZE_CHECK: DIRECTORY IS LARGER THAN WHAT THE MENU ARRAY CAN HOLD\n");
    print("Found a directory", 0, 0, 1);
    print("that is too large", 0, 1, 0);
    print("to be indexed fully.", 0, 2, 0);
    print("You can fix", 0, 3, 0);
    print("this in settings", 0, 4, 0);
    print("with 'Split Folder'", 0, 5, 0);
    print(directory.name(), 0, 6, 0);
    print(dir_size_string, 0, 7, 0);
    display.display();
    wait();
    directory.close();
    return false;
  }
  directory.close();
  return true;
}


void update_i2s_config() {
  auto config = i2s.defaultConfig(TX_MODE);
  config.copyFrom(info);
  config.pin_bck = I2S_BCK_IO;
  config.pin_ws = I2S_LRCK_IO;
  config.pin_data = I2S_DATA_IO;
  config.buffer_count = 8;
  config.buffer_size = 1024;
  i2s.end();
  i2s.begin(config);
}

void pick_random_song() {
  
}

int find_avaliable_array_position(char array[][LIST_LENGTH], int array_size) {
  int i;
  for (i = 0; array[i][0] != '\0'; i++) {

    if (i > array_size / LIST_LENGTH) {
      printf("FIND_AVALIABLE_ARRAY_POSITION: Array is too small! May need to increase total size!\n");
      printf("FIND_AVALIABLE_ARRAY_POSITION: Array height is %d, current position is %d\n", array_size / LIST_LENGTH, i);
      return -1; //larger than the amount of entries in the first dimension
    }
  }
  printf("FIND_AVALIABLE_ARRAY_POSITION: Found position at %d out of %d\n", i, array_size / LIST_LENGTH);
  return i;
}

void generate_queue(char path[LIST_LENGTH]) {
  xSemaphoreTake(sd_mutex, portMAX_DELAY);
  File directory = SD.open(path);
  if (!directory) {
    printf("GENERATE_QUEUE: File not found?\n");
    directory.close();
    return;
  }
  if (!directory.isDirectory()) {
    printf("GENERATE_QUEUE: File is not directory.\n");
  }
  if (!print_big_daddy_alloc(256 * LIST_LENGTH)) {
    return;
  }
  char (*queue_array)[LIST_LENGTH] = (char (*)[LIST_LENGTH])malloc(256 * LIST_LENGTH);
  clear_menu_array(queue_array, 256 * LIST_LENGTH);
  recursive_directory_search(directory, queue_array, 256 * LIST_LENGTH, path);
  File queue_file = SD.open("/queue.conf", "w");
  for (int i = 0; queue_array[i][0] != '\0'; i++) {
    printf("GENERATE_QUEUE: Writing %s to file\n", queue_array[i]);
    queue_file.println(queue_array[i]);
  }
  queue_file.close();
  directory.close();
  xSemaphoreGive(sd_mutex);
  free(queue_array);
}

void recursive_directory_search(File directory, char queue_array[][LIST_LENGTH], int array_size, char path[LIST_LENGTH]) {
  printf("RECURSIVE_DIRECTORY_SEARCH: Searching %s\n", path);
  while (1) {
    File entry = directory.openNextFile();
    if (!entry) {
      printf("RECURSIVE_DIRECTORY_SEARCH: Nothing to search\n");
      entry.close();
      break;
    }
    char new_path[LIST_LENGTH];
    sprintf(new_path, "%s/%s", path, entry.name());
    if (entry.isDirectory()) {
      printf("RECURSIVE_DIRECTORY_SEARCH: Directory found at %s\n", entry.name());
      recursive_directory_search(entry, queue_array, array_size, new_path);
    } else if (strstr(entry.name(), ".wav")) {
      printf("RECURSIVE_DIRECTORY_SEARCH: Copying %s to queue array\n", new_path);
      strcpy(queue_array[find_avaliable_array_position(queue_array, array_size)], new_path);
    } else {
      printf("RECURSIVE_DIRECTORY_SEARCH: Non WAV file found %s\n", new_path);
    }
  }
}

void queue_next_song(const char* path) {
  char current_entry[LIST_LENGTH];
  File file = SD.open(path, "r");
  bool found = false;
  while (file.available()) {
    int len = file.readBytesUntil('\n', current_entry, sizeof(current_entry) - 1);
    if (current_entry[0] == '\n' || current_entry[0] == '\r') {
      continue;
    }
    current_entry[len] = '\0';
    if (next_song[0] == '\0' && !strstr(Song.path, current_entry)) {
      strcpy(next_song, current_entry);
      printf("QUEUE_NEXT_SONG: Next song is %s\n", next_song);
      break;
    } else if (strstr(current_entry, Song.path) == 0) { //entries are stored as full paths
      len = file.readBytesUntil('\n', next_song, sizeof(next_song) - 1); //read next line
      next_song[len] = '\0';
      printf("QUEUE_NEXT_SONG: Next song is %s\n", next_song);
      break;
    } else {
      printf("QUEUE_NEXT_SONG: Error, next song conditions not satisfied. Path: %s Current: %s Next: %s Entry: %s\n", path, Song.path, next_song, current_entry);
    }
  }
  file.close();
}

void clear_menu_array(char array[][LIST_LENGTH], int size) {
  memset(array, 0, size);
}

bool print_big_daddy_alloc(int bytes) {
  uint32_t heapsize = ESP.getFreeHeap();
  uint32_t blocksize = ESP.getMaxAllocHeap();
  uint32_t stacksize = uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t);
  if (bytes > heapsize) {
    printf("***FATAL*** ALLOC: ALLOCATION IS LARGER THAN AVAL HEAP MEMORY\n");
    printf("ALLOC: Memory about to be allocated: %uKB\nALLOC: Avaliable heap memory: %uKB\nALLOC: Difference is %u\n",(uint32_t) bytes / 1024, heapsize / 1024, (heapsize - (uint32_t) bytes));
    print("FATAL: Allocation is", 0, 0, 1);
    print("larger than aval", 0, 1, 0);
    print("memory.", 0, 2, 0);
    print("Aborting function.", 0, 4, 0);
    display.display();
    delay(100);
    wait();
    return false;
  }
  if (bytes > blocksize) {
    printf("***FATAL*** ALLOC: ALLOCATION IS LARGER THAN LARGEST FREE BLOCK IN HEAP\n");
    printf("ALLOC: Memory about to be allocated: %uKB\nALLOC: Largest aval block in heap: %uKB\nALLOC: Difference is %u\n",(uint32_t) bytes / 1024, blocksize / 1024, (blocksize - (uint32_t) bytes));
    print("FATAL: Allocation is", 0, 0, 1);
    print("larger than", 0, 1, 0);
    print("largest block.", 0, 2, 0);
    print("Aborting function.", 0, 4, 0);
    display.display();
    delay(100);
    wait();
    return false;
  }
  printf("ALLOC: Heap free: %uKB, memory about to be allocated: %uKB\nALLOC: Difference is %u bytes\nALLOC: Largest aval block in heap: %uKB\nALLOC: Difference is %u\nALLOC: Free memory in stack: %uKB\nALLOC: Difference is %u bytes\n", heapsize / 1024, (uint32_t) bytes / 1024, (heapsize - (uint32_t) bytes), blocksize / 1024, (blocksize - (uint32_t) bytes), stacksize / 1024, (stacksize - (uint32_t) bytes));
  return true;
}

void calibrate() {
  int up_samples = 0;
  int down_samples = 0;
  int forw_samples = 0;
  int back_samples = 0;

  int threshhold = 600;
  int sample_amount = 100;
  print("Calibrating..", 0, 0, 1);
  print("Follow instructions", 0, 2, 0);
  print("Failure to will break", 0, 3,0);
  print("input", 0, 4 ,0);
  print("Hold the UP button", 0, 6, 0);
  display.display();
  delay(700);
  while (1) {
    int up = analogRead(BUTTONS);
    if (up > threshhold) { //filter possible noise
      for (int i = 0; i < sample_amount; i++) {
        up = analogRead(BUTTONS);
        print("Hold the UP button", 0, 0, 1);
        display.setCursor(0, 3 * CHAR_H);
        display.printf("Collected %d / %d", i, sample_amount);
        display.display();
        if (up < threshhold) {
          print("Keep holding", 0, 0, 1);
          display.display();
          wait();
          i--;
          continue;
        } 
        up_samples += up;
      }
      break;
    }
  }
  while (analogRead(BUTTONS) > threshhold) {
    print("Release button", 0, 0, 1);
    display.display();
  }
  print("Hold the DOWN button", 0, 0, 1);
  display.display();
  while (1) {
    int down = analogRead(BUTTONS);
    if (down > threshhold) { //filter possible noise
      for (int i = 0; i < sample_amount; i++) {
        down = analogRead(BUTTONS);
        print("Hold the DOWN button", 0, 0, 1);
        display.setCursor(0, 3 * CHAR_H);
        display.printf("Collected %d / %d", i, sample_amount);
        display.display();
        if (down < threshhold) {
          print("Keep holding", 0, 0, 1);
          display.display();
          wait();
          i--;
          continue;
        } 
        down_samples += down;
      }
      break;
    }
  }
  while (analogRead(BUTTONS) > threshhold) {
    print("Release button", 0, 0, 1);
    display.display();
  }
  print("Hold the RIGHT button", 0, 0, 1);
  display.display();
  while (1) {
    int forw = analogRead(BUTTONS);
    if (forw > threshhold) { //filter possible noise
      for (int i = 0; i < sample_amount; i++) {
        forw = analogRead(BUTTONS);
        print("Hold the RIGHT button", 0, 0, 1);
        display.setCursor(0, 3 * CHAR_H);
        display.printf("Collected %d / %d", i, sample_amount);
        display.display();
        if (forw < threshhold) {
          print("Keep holding", 0, 2, 1);
          display.display();
          wait();
          i--;
          continue;
        } 
        forw_samples += forw;
      }
      break;
    }
  }
  while (analogRead(BUTTONS) > threshhold) {
    print("Release button", 0, 0, 1);
    display.display();
  }
  print("Hold the LEFT button", 0, 0, 1);
  display.display();
  while (1) {
    int back = analogRead(BUTTONS);
    if (back > threshhold) { //filter possible noise
      for (int i = 0; i < sample_amount; i++) {
        back = analogRead(BUTTONS);
        print("Hold the LEFT button", 0, 0, 1);
        display.setCursor(0, 3 * CHAR_H);
        display.printf("Collected %d / %d", i, sample_amount);
        display.display();
        if (back < threshhold) {
          print("Keep holding", 0, 0, 1);
          display.display();
          wait();
          i--;
          continue;
        } 
        back_samples += back;
      }
      break;
    }
  }
  up_samples = up_samples / sample_amount;
  down_samples = down_samples / sample_amount;
  forw_samples = forw_samples / sample_amount;
  back_samples = back_samples / sample_amount;
  while (analogRead(BUTTONS) > threshhold) {
    print("Release button", 0, 0, 1);
    display.display();
  }
  print("Averages:", 0, 0, 1);
  display.setCursor(0, 2 * CHAR_H);
  display.printf("Up: %d", up_samples);
  display.setCursor(0, 3 * CHAR_H);
  display.printf("Down: %d", down_samples);
  display.setCursor(0, 4 * CHAR_H);
  display.printf("Select: %d", forw_samples);
  display.setCursor(0, 5 * CHAR_H);
  display.printf("Back: %d", back_samples);
  print("Enter to cont.", 0, 7, 0);
  display.display();
  wait();
  File file = SD.open("/input.conf", "w");
  file.printf("%d\r\n%d\r\n%d\r\n%d\r\n", up_samples, down_samples, forw_samples, back_samples);
  file.close();
}

void verify_menu(){
  xSemaphoreTake(sd_mutex, portMAX_DELAY);
  File directory = SD.open("/");
  printf("VERIFY_MENU: Checking /\n");
  File file = directory.openNextFile();
  int verified = 0;
  while (file) {
   if (strcmp("Play", file.name()) == 0 || strcmp("Settings", file.name()) == 0) {
      verified = 1;
    }
    file = directory.openNextFile();
  }
  directory.close();
  xSemaphoreGive(sd_mutex);
  if (!verified) {
    printf("VERIFY_MENU: Did not find menu entries\n");
    print("Cannot find", 0, 0, 1);
    print("Menu entries", 0, 1, 0);
    print("Resetting...", 0, 2, 0);
    display.display();
    delay(500);
    reset_menu();
  }
}

struct Execute Funcs[] = {
  {"Reset Menu", reset_menu},
  {"Reset Settings", reset_settings},
  {"Reset All", reset_all},
  {"Hardware Info", hardware_info},
  {"Restart", restart},
  {"Playing", currently_playing},
  {"Create Playlist", create_playlist_wrapper}, //Execute doesnt accept bools
  {"Delete Playlist", delete_playlist}, 
  {"Power Off", poweroff},
  {"Volume", volume_menu},
  //do NOT display these functions.
  {"Toggle Loop", NULL},
  {"Add to Playlist", add_to_playlist}, 
  {"Add to queue", NULL}, 
  {"Add to next up", NULL}, 
  {"Delete file", NULL}
};

void freadlines(File file, char list[][LIST_LENGTH]) {
  int i = 0;
  while (file.available()) {
    int len = file.readBytesUntil('\n', list[i], sizeof(list[i]) - 1);
    if (list[i][0] == '\n' || list[i][0] == '\r') {
      continue;
    }
    list[i][len] = '\0';
    printf("FREADLINES: %s\n", list[i]);
    i++;
  }
}

void write_config() {
  xSemaphoreTake(sd_mutex, portMAX_DELAY);
  printf("WRITE_CONFIG: opening config file path\n");
  File config_file = SD.open(CONFIG, "w");
  char value_to_write[128];
  printf("WRITE_CONFIG: writing user values\n");
  sprintf(value_to_write, "Brightness: %d\n", User.brightness);
  config_file.println(value_to_write);
  sprintf(value_to_write, "Volume: %d\n", User.volume);
  config_file.println(value_to_write);
  config_file.close();
  printf("WRITE_CONFIG: values written, closing file.\n");
  xSemaphoreGive(sd_mutex);
}

bool read_config() {
  xSemaphoreTake(sd_mutex, portMAX_DELAY);
  File config_file = SD.open(CONFIG);

  if (!config_file) {
    printf("READ_CONFIG: Config file not found.\n");
    xSemaphoreGive(sd_mutex);
    return false;
  }
  char config[8][LIST_LENGTH] = {0};
  freadlines(config_file, config);
  for (int i = 0; config[i][0] != '\0'; i++) {
    printf("READ_CONFIG: Updating line %d with %s\n", i, config[i]);
    update_config(config[i]);
  }
  config_file.close();
  printf("READ_CONFIG: Closed config file\n");
  memset(config, 0, sizeof(config));
  printf("READ_CONFIG: Set config array to 0 for next population\n");
  File input_file = SD.open(INPUT);
  printf("READ_CONFIG: Opening input file\n");
  if (!input_file) {
    printf("READ_CONFIG: Input file not found.\n");
    xSemaphoreGive(sd_mutex);
    return false;
  }
  freadlines(input_file, config);
  for (int i = 0; config[i][0] != '\0'; i++) {
    if (i == 0) {
      UP = atoi(config[i]);
      printf("READ_CONFIG: Assigned UP button value to %s\n", config[i]);
    } else if (i == 1) {
      DOWN = atoi(config[i]);
      printf("READ_CONFIG: Assigned DOWN button value to %s\n", config[i]);
    } else if (i == 2) {
      SELECT = atoi(config[i]);
      printf("READ_CONFIG: Assigned SELECT button value to %s\n", config[i]);
    } else if (i == 3) {
      BACK = atoi(config[i]);
      printf("READ_CONFIG: Assigned BACK button value to %s\n", config[i]);
    }
  }
  xSemaphoreGive(sd_mutex);
  return true;
}

void update_config(const char *entry) {
  char name[64];
  char value[64];
  if (entry[0] == '\0' || entry[0] == '\r' || entry[0] == '\n') {
    printf("UPDATE_CONFIG: Invalid entry assignment, empty.\n");
    return;
  } else if (strstr(":", entry)) {
    printf("UPDATE_CONFIG: Invalid entry assignment, no colon to split.\n");
    return;
  }
  int name_pos = 0;
  for (name_pos; entry[name_pos] != ':'; name_pos++) {
    name[name_pos] = entry[name_pos];
  }
  name[name_pos++] = '\0';
  name_pos++;
  printf("UPDATE_CONFIG: Name isolated from config: %s\n", name);

  int value_name_offset = 0;
  while (entry[name_pos] != '\0') {
    value[value_name_offset] = entry[name_pos];
    value_name_offset++;
    name_pos++;
  }

  value[value_name_offset] = '\0';
  printf("UPDATE_CONFIG: Value isolated from config: %s\n", value);
  int config_value;
  
  if (!strcmp(name, "Volume")) {
    config_value = atoi(value);
    printf("UPDATE_CONFIG: Assigning value to Volume\n");
    User.volume = config_value;
    printf("UPDATE_CONFIG: Volume assigned: %d\n", User.volume);

  } else if (!strcmp(name, "Brightness")) {
    config_value = atoi(value);
    printf("UPDATE_CONFIG: Assigning value to Brightness\n");
    User.brightness = config_value;
    printf("UPDATE_CONFIG: Brightness assigned: %d\n", User.brightness);
  }
}

bool is_executable(const char *entry) {
  for (size_t i = 0; i < sizeof(Funcs) / sizeof(Funcs[0]); i++) {
    if (!strcmp(entry, Funcs[i].name)) {
      printf("IS_EXECUTABLE: Entry is executable\n");
      return true;
    }
  }
  printf("IS_EXECUTABLE: Entry is NOT executable\n");
  return false;
}

void execute(const char *executable) {
  for (size_t i = 0; i < sizeof(Funcs) / sizeof(Funcs[0]); i++) {
    if (!strcmp(executable, Funcs[i].name)) {
      Funcs[i].call();
      return;
    }
  }
  printf("EXECUTE: No executable found for %s, why?\n", executable);
}

void custom_navigate(const char custom_menu[][LIST_LENGTH], int *custom_cursor, int *custom_offset, int input) {
  //printf("INPUT: %d",input);
  //up 1, down -1, enter 3, back 2
  if (!input) {
    return;
  }
  display.setCursor(0, *custom_cursor *  CHAR_H);
  if (User.cursor_mode == ARROW) {
    display.setTextColor(BLACK);
    display.print(">");
    display.setTextColor(WHITE);
  } else if (User.cursor_mode == HIGHLIGHT) {
    display.setTextColor(WHITE);
    display.fillRect(0, *custom_cursor * CHAR_H, (len(on_screen_menu[*custom_cursor]) * CHAR_W) + (2 * CHAR_H), CHAR_H, BLACK);//+2 for spaces
    display.setTextColor(WHITE);
    display.printf("  %s", on_screen_menu[*custom_cursor]);
  }
  if (input == -1) {
    if (*custom_cursor + *custom_offset < menu_size - 1) {
        if (((*custom_cursor + 1) * CHAR_H) > SCREEN_HEIGHT - CHAR_H) {
          *custom_offset++;
          printf("NAVIGATE: Cursor offset is %d\n", *custom_offset);
          display_custom_menu(on_screen_menu, *custom_cursor, *custom_offset, false);
        } else {
          *custom_offset = 0;
          *custom_cursor++;
        }
        display.setCursor(0, *custom_cursor *  CHAR_H);
        if (User.cursor_mode == ARROW) {
          display.print(">");
        } else if (User.cursor_mode == HIGHLIGHT) {
          display.setTextColor(BLACK);
          display.fillRect(0, *custom_cursor * CHAR_H, (len(on_screen_menu[*custom_cursor]) * CHAR_W) + (2 * CHAR_H), CHAR_H, WHITE); //+2 for spaces
          display.printf("  %s", on_screen_menu[*custom_cursor]);
          display.setTextColor(WHITE);
        }
        display.display();
        printf("NAVIGATE: Moving down: %d\n", *custom_cursor);
      }
  } else if (input == 1) {
    printf("NAVIGATE: Pos %d\n", *custom_cursor);
    if (*custom_cursor - 1 > -1) {
      if (*custom_offset) {
        *custom_offset--;
        printf("NAVIGATE: Cursor offset is %d\n", *custom_offset);
        display_custom_menu(on_screen_menu, *custom_cursor, *custom_offset, false);
      } else {
        *custom_cursor--;
      }
      display.setCursor(0, *custom_cursor *  CHAR_H);
      if (User.cursor_mode == ARROW) {
        display.print(">");
      } else if (User.cursor_mode == HIGHLIGHT) {
        display.setTextColor(BLACK);
        display.fillRect(0, *custom_cursor * CHAR_H, (len(on_screen_menu[*custom_cursor]) * CHAR_W) + (2 * CHAR_H), CHAR_H, WHITE);//+2 for spaces
        display.printf("  %s", on_screen_menu[*custom_cursor]);
        display.setTextColor(WHITE);
      }
      display.display();
    }
  }
}

void navigate(int input) {
  //printf("INPUT: %d",input);
  //up 1, down -1, enter 3, back 2
  if (!input) {
    return;
  }
  display.setCursor(0, cursor_position *  CHAR_H);
  if (User.cursor_mode == ARROW) {
    display.setTextColor(BLACK);
    display.print(">");
    display.setTextColor(WHITE);
  } else if (User.cursor_mode == HIGHLIGHT) {
    display.setTextColor(WHITE);
    display.fillRect(0, cursor_position * CHAR_H, (len(on_screen_menu[cursor_position]) * CHAR_W) + (2 * CHAR_H), CHAR_H, BLACK);//+2 for spaces
    display.setTextColor(WHITE);
    display.printf("  %s", on_screen_menu[cursor_position]);
  }
  if (input == -1) {
    if (cursor_position + cursor_offset < menu_size - 1) {
        if (((cursor_position + 1) * CHAR_H) > SCREEN_HEIGHT - CHAR_H) {
          cursor_offset++;
          printf("NAVIGATE: Cursor offset is %d\n", cursor_offset);
          display_menu(false);
        } else {
          cursor_offset = 0;
          cursor_position++;
        }
        display.setCursor(0, cursor_position *  CHAR_H);
        if (User.cursor_mode == ARROW) {
          display.print(">");
        } else if (User.cursor_mode == HIGHLIGHT) {
          display.setTextColor(BLACK);
          display.fillRect(0, cursor_position * CHAR_H, (len(on_screen_menu[cursor_position]) * CHAR_W) + (2 * CHAR_H), CHAR_H, WHITE); //+2 for spaces
          display.printf("  %s", on_screen_menu[cursor_position]);
          display.setTextColor(WHITE);
        }
        display.display();
        printf("NAVIGATE: Moving down: %d\n", cursor_position);
      }
  } else if (input == 1) {
    printf("NAVIGATE: Pos %d\n", cursor_position);
    if (cursor_position - 1 > -1) {
      if (cursor_offset) {
        cursor_offset--;
        printf("NAVIGATE: Cursor offset is %d\n", cursor_offset);
        display_menu(false);
      } else {
        cursor_position--;
      }
      display.setCursor(0, cursor_position *  CHAR_H);
      if (User.cursor_mode == ARROW) {
        display.print(">");
      } else if (User.cursor_mode == HIGHLIGHT) {
        display.setTextColor(BLACK);
        display.fillRect(0, cursor_position * CHAR_H, (len(on_screen_menu[cursor_position]) * CHAR_W) + (2 * CHAR_H), CHAR_H, WHITE);//+2 for spaces
        display.printf("  %s", on_screen_menu[cursor_position]);
        display.setTextColor(WHITE);
      }
      display.display();
    }
  } else if (input == 2) {
    printf("NAVIGATE: Moving backward before: %s\n", User.working_directory);
    update_working_directory("");
    printf("NAVIGATE: Moving backward after: %s\n", User.working_directory);
    cursor_offset = 0;
    cursor_position = 0;
    list_directory();
    display_menu();
  } else if (input == 3) {
    if (strstr(menu[cursor_position + cursor_offset], ".wav")) {
      char file_path[1024];
      sprintf(file_path, "%s%s", User.working_directory, menu[cursor_position + cursor_offset]);
      printf("NAVIGATE: Playing %s\n", file_path);
      play(file_path);
      display_menu();
      return;
    }
    
    if (is_executable(menu[cursor_position + cursor_offset])) {
      printf("NAVIGATE: Executing: %s\n", menu[cursor_position + cursor_offset]);
      execute(menu[cursor_position]); //could call from is_executable but doing this for readability
      printf("NAVIGATE: Finished execution.\n");
    } else {
      printf("NAVIGATE: Moving forward before: %s\n", User.working_directory);
      update_working_directory(menu[cursor_position + cursor_offset]);
      printf("NAVIGATE: Moving forward after: %s\n", User.working_directory);
      list_directory();
    }
    printf("NAVIGATE: Displaying menu\n");
    cursor_position = 0;
    cursor_offset = 0;
    display_menu();
  }
}

int input() {
  if (millis() - start >= BUTTON_TIME) {
    start = millis();
    int inp = get_input();
    return inp;
  }
  return 0;
}

void stat() {
  char buffer[1024];
  vTaskGetRunTimeStats(buffer);
  printf("%s", buffer);
}

void first_start() {
  print("It looks like this", 0, 0, 1);
  print("is your first time", 0, 1, 0);
  print("turning on your Wav", 0, 2, 0);
  print("player!", 0, 3, 0);
  print("Lets get you set up.", 0, 4, 0);
  print("Press to cont.", 0, 6, 0);
  display.display();
  delay(500);
  wait();
  print("***Note:", 0, 0, 1);
  print("The Wav Player only", 0, 1, 0);
  print("supports 16bit, 24bit", 0, 2, 0);
  print("and 32bit Wav files", 0, 3, 0);
  print("Press to cont.", 0, 5, 0);
  display.display();
  delay(500);
  wait();
  print("Next we will", 0, 0, 1);
  print("calibrate your input", 0, 1, 0);
  print("This also serves to", 0, 2, 0);
  print("map your inputs, and", 0, 3, 0);
  print("can be redone in", 0, 4, 0);
  print("in settings", 0, 5, 0);
  print("or when a new SD card", 0, 6, 0);
  print("is inserted (press cont)", 0, 7, 0);
  display.display();
  delay(500);
  wait();
  print("***Note:", 0, 0, 1);
  print("If you press many", 0, 1, 0);
  print("buttons or press", 0, 2, 0);
  print("different buttons", 0, 3, 0);
  print("during a single", 0, 4, 0);
  print("calibation,", 0, 5, 0);
  print("input will not work", 0, 6, 0);
  print("Press to cont.", 0, 7, 0);
  display.display();
  delay(500);
  wait();
  delay(500);
  write_config();
  calibrate();
  read_config();
}

void setup() {
  Serial.begin(115200);
  analogReadResolution(ANALOG_RESOLUTION);
  delay(500);
    //ssd1306/1315
  printf("SETUP: Configuring display ssd1306 or ssd1315\n");
  display.begin(SSD1306_SWITCHCAPVCC, 0x3C);
  display.setTextSize(1);
  display.setTextColor(WHITE);
  display.setTextWrap(false);
  Wire.setClock(400000);
  printf("SETUP: Setting display brightness\n");
  display.ssd1306_command(SSD1306_SETCONTRAST);
  display.ssd1306_command(User.brightness);
  delay(100);
  print("Running DEBUG build", 0, 1, 1);
  print("Please check serial", 0, 2, 0);
  print("Output. Device sleep", 0, 3, 0);
  print("is also off", 0, 4, 0);
  print("**********************", 0, 0, 0);
  print("**********************", 0, 7, 0);
  display.display();
  delay(3000);
  //PCM5102A i2s setup
  printf("SETUP: Configuring PCM5102A I2S\n");
  auto config = i2s.defaultConfig(TX_MODE);
  config.copyFrom(info);
  config.pin_bck = I2S_BCK_IO;
  config.pin_ws = I2S_LRCK_IO;
  config.pin_data = I2S_DATA_IO;
  config.buffer_count = 8;
  config.buffer_size = 1024;
  i2s.begin(config);
  Song.sample_rate = info.sample_rate;

  delay(100);
  printf("SETUP: Starting SPI for SD Card\n");
  spi.begin(SCK, MISO, MOSI, CS);

  if (!SD.begin(CS, spi, SD_SPI_HZ)) {
    //strlcpy(menu[5], "Remount Card");
    if (SD.cardType() == CARD_NONE) {
      printf("SETUP: No SD card\n");
      print("No SD card attached", 0, 0, 1);
      display.display();
      delay(2000);
    } else {
      printf("SETUP: Failed to mount SD card\n");
      print("SD card mount fail", 0, 0, 1);
      display.display();
      delay(2000);
    }
  } else {
    printf("SETUP: SD Started\n");

  }
  sd_mutex = xSemaphoreCreateMutex();
  xTaskCreate(audio_task, "audio", 6144, nullptr, 5, nullptr);
  printf("SETUP: Created SD mutex and audio task\n");

  if (!read_config()) {
    first_start();
  }
  printf("SETUP: Configuration populated, continuing to startup\n");

  static const char names[] = {
    'Z', 'I', 'N', '\0'
  };
  display.clearDisplay();
  int len;
  for (len = 0; names[len] != '\0'; len++);
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    display.setCursor(((SCREEN_WIDTH / 2) - (len * 2)) + (i * CHAR_W), (SCREEN_HEIGHT / 3) - CHAR_H);
    display.print(names[i]);
    delay(400);
    display.display();
 }
  display.setCursor( (SCREEN_WIDTH / 2) - (len * 2), (SCREEN_HEIGHT / 3));
  delay(200);
  display.print("OS");
  display.display();
  printf("SETUP: Displayed welcome message\n");
  delay(100);
  for (int i = 0; i <= SCREEN_WIDTH; i = i + 4){ 
    delay(1);
    display.fillRect(0, SCREEN_HEIGHT / 2, i, 4, WHITE);
    display.display();
  }
  printf("SETUP: Displayed loading bar\n");
  printf("SETUP: Verifying menu\n");
  verify_menu();
  printf("SETUP: Verifying directory sizes\n");
  verify_directory_bounds("/");
  printf("SETUP: Menu verified, setting sleep millis\n");
  start_sleep = millis();
  start_dsleep = millis();
  start = millis();
  stat();
  generate_queue("/Play/Library");
  printf("SETUP: Entering userspace\n");
  update_working_directory("");
  list_directory();
  display_menu();

}

/*
instead of acting during an open window, use millis to wait and keep the window open until the next input.
makes for more resposive input as well as better control over timing as there is no 'missing the window'
*/

void loop() { 
  if (millis() - start >= BUTTON_TIME && !input_paused) {
    start = millis();
    int inp = get_input(); 
    navigate(inp);
  } else if (millis() - start >= BUTTON_TIME && input_paused) {
    start = millis();
    int inp = get_input();
    if (inp != 0) {
      printf("Input blocked!");
    }
  }
  if (millis() - start_sleep >= SLEEP_INT && !DEBUG) {
    sleepy(1);
  }
}