package gen

import (
	"path/filepath"
	"reflect"
	"testing"
)

func TestDeployLevelsFanin(t *testing.T) {
	pg, err := ParseCallGraph(filepath.Join("..", "..", "tests", "fanin-lb-scale", "callgraph.json"))
	if err != nil {
		t.Fatalf("parse: %v", err)
	}
	want := [][]string{{"shared"}, {"backend1", "backend2"}, {"frontend"}}
	if got := deployLevels(pg); !reflect.DeepEqual(got, want) {
		t.Fatalf("deployLevels = %v, want %v", got, want)
	}
	if got := quotedLevels(want); got != `"shared" "backend1 backend2" "frontend"` {
		t.Fatalf("quotedLevels = %s", got)
	}
}
