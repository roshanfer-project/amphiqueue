package gen

import (
	"encoding/json"
	"fmt"
	"os"
)

// System holds the configs/systems.json knobs the generator writes into sidecar ConfigMaps.
type System struct {
	LateBinding                     string  `json:"late_binding"`
	IngressConcurrentCreditRequests bool    `json:"ingress_concurrent_credit_requests"`
	OverCommitment                  float64 `json:"over_commitment"`
}

// LoadSystems reads the system registry (configs/systems.json); exec/systems.py validates it.
func LoadSystems(path string) (map[string]System, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	var systems map[string]System
	if err := json.Unmarshal(data, &systems); err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	return systems, nil
}

func (pg *ParsedGraph) system(mode string) System {
	s, ok := pg.Systems[mode]
	if !ok {
		panic("system not in configs/systems.json: " + mode)
	}
	return s
}
