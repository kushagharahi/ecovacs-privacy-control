package habridge

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"sync"
	"testing"
	"time"

	mqtt "github.com/eclipse/paho.mqtt.golang"
)

type fakeToken struct{}

func (fakeToken) Wait() bool                       { return true }
func (fakeToken) WaitTimeout(time.Duration) bool   { return true }
func (fakeToken) Done() <-chan struct{}            { ch := make(chan struct{}); close(ch); return ch }
func (fakeToken) Error() error                     { return nil }

type publishedMsg struct {
	topic    string
	retained bool
	payload  string
}

type fakeMQTTClient struct {
	mu       sync.Mutex
	subs     map[string]mqtt.MessageHandler
	publishes []publishedMsg
}

func newFakeMQTTClient() *fakeMQTTClient {
	return &fakeMQTTClient{subs: make(map[string]mqtt.MessageHandler)}
}

func (f *fakeMQTTClient) IsConnected() bool      { return true }
func (f *fakeMQTTClient) IsConnectionOpen() bool { return true }
func (f *fakeMQTTClient) Connect() mqtt.Token    { return fakeToken{} }
func (f *fakeMQTTClient) Disconnect(uint)        {}
func (f *fakeMQTTClient) Publish(topic string, _ byte, retained bool, payload interface{}) mqtt.Token {
	f.mu.Lock()
	defer f.mu.Unlock()
	var s string
	switch v := payload.(type) {
	case string:
		s = v
	case []byte:
		s = string(v)
	}
	f.publishes = append(f.publishes, publishedMsg{topic: topic, retained: retained, payload: s})
	return fakeToken{}
}
func (f *fakeMQTTClient) Subscribe(topic string, _ byte, cb mqtt.MessageHandler) mqtt.Token {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.subs[topic] = cb
	return fakeToken{}
}
func (f *fakeMQTTClient) SubscribeMultiple(map[string]byte, mqtt.MessageHandler) mqtt.Token {
	return fakeToken{}
}
func (f *fakeMQTTClient) Unsubscribe(...string) mqtt.Token       { return fakeToken{} }
func (f *fakeMQTTClient) AddRoute(string, mqtt.MessageHandler)   {}
func (f *fakeMQTTClient) OptionsReader() mqtt.ClientOptionsReader { return mqtt.ClientOptionsReader{} }

type fakeMQTTMessage struct {
	topic   string
	payload []byte
}

func (m fakeMQTTMessage) Duplicate() bool   { return false }
func (m fakeMQTTMessage) Qos() byte         { return 0 }
func (m fakeMQTTMessage) Retained() bool    { return false }
func (m fakeMQTTMessage) Topic() string     { return m.topic }
func (m fakeMQTTMessage) MessageID() uint16 { return 1 }
func (m fakeMQTTMessage) Payload() []byte   { return m.payload }
func (m fakeMQTTMessage) Ack()              {}

func TestSoundboardDiscoveryAndAutoReset(t *testing.T) {
	var apiCalls []string
	var apiMu sync.Mutex
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		apiMu.Lock()
		apiCalls = append(apiCalls, r.URL.RequestURI())
		apiMu.Unlock()
		w.WriteHeader(http.StatusOK)
	}))
	defer srv.Close()

	mc := newFakeMQTTClient()
	if err := PublishHADiscovery(mc, "homeassistant", "ecovacs/TESTSN", "TESTSN"); err != nil {
		t.Fatalf("PublishHADiscovery failed: %v", err)
	}

	var sndCfg struct {
		Options []string `json:"options"`
	}
	foundCfg := false
	foundInitIdle := false
	for _, p := range mc.publishes {
		if p.topic == "homeassistant/select/ozmo_930_snd/config" {
			foundCfg = true
			if err := json.Unmarshal([]byte(p.payload), &sndCfg); err != nil {
				t.Fatalf("invalid soundboard JSON: %v", err)
			}
		}
		if p.topic == "ecovacs/TESTSN/last_sound" && p.payload == SoundboardIdleOption {
			foundInitIdle = true
		}
	}
	if !foundCfg || len(sndCfg.Options) < 2 || sndCfg.Options[0] != SoundboardIdleOption {
		t.Fatalf("expected %q as first option, got %v", SoundboardIdleOption, sndCfg.Options)
	}
	if !foundInitIdle {
		t.Fatalf("expected initial last_sound reset to %q", SoundboardIdleOption)
	}

	b := NewBridge(Config{ControllerURL: srv.URL, RobotSN: "TESTSN", MQTTTopic: "ecovacs"}, srv.Client())
	b.subscribeTopics(mc, "ecovacs/TESTSN", "ecovacs/TESTSN")

	handler := mc.subs["ecovacs/TESTSN/play_sound"]
	if handler == nil {
		t.Fatalf("missing subscription for play_sound")
	}

	// Selecting the idle placeholder must be a no-op
	handler(mc, fakeMQTTMessage{topic: "ecovacs/TESTSN/play_sound", payload: []byte(SoundboardIdleOption)})
	apiMu.Lock()
	if len(apiCalls) != 0 {
		t.Fatalf("idle option should not trigger playSound API, got %v", apiCalls)
	}
	apiMu.Unlock()

	// Selecting the same sound twice in a row must work both times and auto-reset last_sound
	mc.mu.Lock()
	mc.publishes = nil
	mc.mu.Unlock()

	handler(mc, fakeMQTTMessage{topic: "ecovacs/TESTSN/play_sound", payload: []byte("30: i am here")})
	time.Sleep(350 * time.Millisecond)
	handler(mc, fakeMQTTMessage{topic: "ecovacs/TESTSN/play_sound", payload: []byte("30: i am here")})
	time.Sleep(350 * time.Millisecond)

	apiMu.Lock()
	if len(apiCalls) != 2 || apiCalls[0] != "/playSound?sid=30" || apiCalls[1] != "/playSound?sid=30" {
		t.Fatalf("expected two /playSound?sid=30 calls, got %v", apiCalls)
	}
	apiMu.Unlock()

	mc.mu.Lock()
	defer mc.mu.Unlock()
	if len(mc.publishes) != 4 {
		t.Fatalf("expected 4 state publishes (val -> idle -> val -> idle), got %+v", mc.publishes)
	}
	if mc.publishes[0].payload != "30: i am here" || mc.publishes[1].payload != SoundboardIdleOption ||
		mc.publishes[2].payload != "30: i am here" || mc.publishes[3].payload != SoundboardIdleOption {
		t.Fatalf("unexpected state sequence: %+v", mc.publishes)
	}
}

func TestPauseAndResumeCommandRouting(t *testing.T) {
	var apiCalls []string
	var apiMu sync.Mutex
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		apiMu.Lock()
		apiCalls = append(apiCalls, r.URL.RequestURI())
		apiMu.Unlock()
		w.WriteHeader(http.StatusOK)
	}))
	defer srv.Close()

	mc := newFakeMQTTClient()
	b := NewBridge(Config{ControllerURL: srv.URL, RobotSN: "TESTSN", MQTTTopic: "ecovacs"}, srv.Client())
	b.subscribeTopics(mc, "ecovacs/TESTSN", "ecovacs/TESTSN")

	cmdHandler := mc.subs["ecovacs/TESTSN/command"]
	segHandler := mc.subs["ecovacs/TESTSN/MapSegmentationCapability/clean/set"]
	if cmdHandler == nil || segHandler == nil {
		t.Fatalf("missing command or segment subscription")
	}

	drainCalls := func() []string {
		apiMu.Lock()
		defer apiMu.Unlock()
		out := append([]string(nil), apiCalls...)
		apiCalls = nil
		return out
	}

	// 1. "start" forwards stateless /clean?act=start so the controller decides start vs resume from live robot state.
	cmdHandler(mc, fakeMQTTMessage{topic: "ecovacs/TESTSN/command", payload: []byte("start")})
	if got := drainCalls(); len(got) != 2 || got[1] != "/clean?act=start" {
		t.Fatalf("expected stateless /clean?act=start for start command, got %v", got)
	}

	// 2. "pause" and explicit "resume" forward directly without bridge-side state caching.
	cmdHandler(mc, fakeMQTTMessage{topic: "ecovacs/TESTSN/command", payload: []byte("pause")})
	if got := drainCalls(); len(got) != 1 || got[0] != "/clean?act=pause" {
		t.Fatalf("expected /clean?act=pause, got %v", got)
	}

	cmdHandler(mc, fakeMQTTMessage{topic: "ecovacs/TESTSN/command", payload: []byte("resume")})
	if got := drainCalls(); len(got) != 2 || got[1] != "/clean?act=resume" {
		t.Fatalf("expected /clean?act=resume, got %v", got)
	}

	_ = segHandler
}
