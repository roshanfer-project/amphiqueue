package gen

import (
	"path/filepath"
	"testing"
)

func testSystems(t *testing.T) map[string]System {
	t.Helper()
	systems, err := LoadSystems(filepath.Join("..", "..", "..", "configs", "systems.json"))
	if err != nil {
		t.Fatalf("load systems: %v", err)
	}
	return systems
}

func TestOverCommitmentForService(t *testing.T) {
	half := 0.5
	pg := &ParsedGraph{
		Services: map[string][]*Node{"set": {{OverCommitment: &half}}, "unset": {{}}},
		Systems:  testSystems(t),
	}
	cases := []struct {
		svc, mode string
		want      float64
	}{
		{"set", "roshanfer", 0.5},
		{"set", "amphiqueue", 0.5},
		{"unset", "roshanfer", 0},
		{"unset", "amphiqueue-edf", 1},
	}
	for _, c := range cases {
		if got := pg.OverCommitmentForService(c.svc, c.mode); got != c.want {
			t.Errorf("%s/%s: got %v, want %v", c.svc, c.mode, got, c.want)
		}
	}
}
