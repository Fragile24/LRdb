package main

import (
	"encoding/json"
	"log"
	"net/http"

	"github.com/ViMinhThang/LRdb/internal/db"
)

type PutRequest struct {
	Key   string `json:"key"`
	Value string `json:"value"`
}

func main() {
	store, err := db.OpenDB("wal.log", 10)
	if err != nil {
		log.Fatalf("failed to open database: %v", err)
	}
	defer store.Close()

	mux := http.NewServeMux()
	mux.HandleFunc("POST /put", func(w http.ResponseWriter, r *http.Request) {
		var req PutRequest
		if err := json.NewDecoder(r.Body).Decode(&req); err != nil {
			http.Error(w, err.Error(), http.StatusBadRequest)
			return
		}
		if req.Key == "" {
			http.Error(w, "key cannot be empty", http.StatusBadRequest)
			return
		}
		if err := store.Put(req.Key, []byte(req.Value)); err != nil {
			http.Error(w, err.Error(), http.StatusInternalServerError)
			return
		}
		w.Write([]byte("OK\n"))
	})

	mux.HandleFunc("GET /get", func(w http.ResponseWriter, r *http.Request) {
		key := r.URL.Query().Get("key")
		if key == "" {
			http.Error(w, "missing key parameter", http.StatusBadRequest)
			return
		}
		value, found := store.Get(key)
		if !found {
			http.Error(w, "key not found", http.StatusNotFound)
			return
		}
		w.Header().Set("Content-Type", "text/plain")
		w.Write(value)
	})

	const addr = ":8080"
	log.Printf("LRdb serving HTTP API on %s", addr)
	log.Fatal(http.ListenAndServe(addr, mux))
}
