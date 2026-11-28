package ecovacs

import (
	"os"
	"path/filepath"
	"testing"
)

func TestDynamicSoundLoading(t *testing.T) {
	// Baseline: Stock sounds only
	os.Unsetenv("CUSTOM_SOUNDS")
	os.Unsetenv("CUSTOM_SOUNDS_FILE")
	os.Unsetenv("CUSTOM_SOUNDS_DIR")
	InitSounds()

	if len(AvailableSounds) != len(StockSounds) {
		t.Fatalf("Expected %d stock sounds, got %d", len(StockSounds), len(AvailableSounds))
	}
	if _, exists := AvailableSounds[Sound(98)]; exists {
		t.Fatalf("Sound 98 should not exist in baseline stock sounds")
	}
	if _, exists := AvailableSounds[Sound(99)]; exists {
		t.Fatalf("Sound 99 should not exist in baseline stock sounds")
	}

	// Dynamic test 1: Load from CUSTOM_SOUNDS environment variable
	os.Setenv("CUSTOM_SOUNDS", `{"98": "Custom Greeting", "99": "Custom Chime"}`)
	InitSounds()
	if AvailableSounds[Sound(98)] != "Custom Greeting" {
		t.Errorf("Expected sound 98 to be 'Custom Greeting', got '%s'", AvailableSounds[Sound(98)])
	}
	if AvailableSounds[Sound(99)] != "Custom Chime" {
		t.Errorf("Expected sound 99 to be 'Custom Chime', got '%s'", AvailableSounds[Sound(99)])
	}

	// Dynamic test 2: Load from directory with descriptive filenames
	tmpDir := t.TempDir()
	os.Unsetenv("CUSTOM_SOUNDS")
	os.Setenv("CUSTOM_SOUNDS_DIR", tmpDir)

	// Create test ogg files
	_ = os.WriteFile(filepath.Join(tmpDir, "95_custom_greeting.ogg"), []byte("dummy"), 0644)
	_ = os.WriteFile(filepath.Join(tmpDir, "96.ogg"), []byte("dummy"), 0644)

	InitSounds()
	if AvailableSounds[Sound(95)] != "custom greeting" {
		t.Errorf("Expected sound 95 to be 'custom greeting', got '%s'", AvailableSounds[Sound(95)])
	}
	if AvailableSounds[Sound(96)] != "Custom Sound 96" {
		t.Errorf("Expected sound 96 to be 'Custom Sound 96', got '%s'", AvailableSounds[Sound(96)])
	}

	// Reset clean baseline
	os.Unsetenv("CUSTOM_SOUNDS_DIR")
	InitSounds()
}
