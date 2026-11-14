package main

import (
	"flag"
	"fmt"
	"log"
	"path/filepath"

	"callgraph-framework/gen"
	"callgraph-framework/viz"
)

func main() {
	out := flag.String("o", "", "output directory for generated benchmark")
	systemsPath := flag.String("systems", "", "system registry (configs/systems.json), required")
	flag.Parse()
	if flag.NArg() < 1 || *systemsPath == "" {
		log.Fatal("usage: gen -systems <systems.json> [-o output-dir] <callgraph.json>")
	}
	systems, err := gen.LoadSystems(*systemsPath)
	if err != nil {
		log.Fatalf("systems: %v", err)
	}
	callgraphPath := flag.Arg(0)
	if *out == "" {
		*out = filepath.Dir(callgraphPath)
	}
	benchmarkName := filepath.Base(*out)
	pg, err := gen.ParseCallGraph(callgraphPath)
	if err != nil {
		log.Fatalf("parse: %v", err)
	}
	pg.Systems = systems
	if err := gen.Generate(callgraphPath, systems, *out, benchmarkName); err != nil {
		log.Fatalf("generate: %v", err)
	}
	callgraphOut := filepath.Join(*out, "callgraph.json")
	pdfOut := filepath.Join(*out, "callgraph.pdf")
	if err := viz.Visualize(callgraphOut, pdfOut); err != nil {
		log.Fatalf("viz: %v", err)
	}
	if err := gen.WriteModeComparison(pg, *out); err != nil {
		log.Fatalf("mode comparison: %v", err)
	}
	fmt.Printf("Generated benchmark in %s (callgraph.pdf, mode-comparison.md, mode-comparison.csv)\n", *out)
}
