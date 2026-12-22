# Κ18: Υλοποίηση Συστημάτων Βάσεων Δεδομένων — Άσκηση 2 (ISAM-Δεικτοδότηση)

## Μέλη Ομάδας
- **Αργυρή Πονηρού** (`sdi2400171`)
- **Γρηγόριος-Χρήστος Ψύλλος** (`sdi2400215`)

---

## Δομή Αρχείων
```text
usbd_assign2/
├── include/
│   ├── bf.h               # BF
│   ├── block_records.h    # Βοηθητικές συναρτήσεις εγγραφών ανά μπλοκ
│   ├── hp_file.h          # HP (Κάναμε ελάχιστες απαραίτητες αλλαγες)
│   ├── io_counter.h       # Μετρητής I/Os
│   ├── isam.h             # Δημόσιο API επιπέδου ISAM & ISAM_BUFFERS_FOR_SORTING
│   ├── isam_internal.h    # Εσωτερικές δομές (ISAM_Info, ISAM_BlockHeader, open files)
│   └── record.h           # Δομή εγγραφής Record
├── lib/
│   └── libbf.so           # Μεταγλωττισμένη βιβλιοθήκη BF
├── src/
│   ├── block_records.c
│   ├── hp_file.c
│   ├── io_counter.c
│   ├── isam.c             # Δημιουργία, άνοιγμα/κλείσιμο, εισαγωγή & αναζήτηση ISAM
│   ├── isam_sort.c        # Εξωτερική ταξινόμηση (in-place heapsort & (B-1)-way merge)
│   ├── main.c
│   └── record.c
├── Makefile
├── README.md
└── report.pdf
```

---

## Μεταγλώττιση
Από τον ριζικό κατάλογο του project:
```bash
make
```
Παράγεται το εκτελέσιμο `./bin/myisam` (με `rpath` προς `./lib`, ώστε να εκτελείται από οποιονδήποτε κατάλογο).

Για καθαρισμό των αρχείων μεταγλώττισης:
```bash
make clean
```
*(Η σταθερά `ISAM_BUFFERS_FOR_SORTING` ορίζεται στο `include/isam.h` με προεπιλεγμένη τιμή `50` και υποστηρίζει τιμές `B >= 3`.)*

---

## Εκτέλεση & Παράμετροι

### Παράμετροι Γραμμής Εντολών
- `-i <input_file>`: Αρχείο εισόδου εγγραφών (υποστηρίζονται τόσο εγγραφές διαχωρισμένες με κενά όσο και μορφή CSV).
- `-r <relation>`: Όνομα αρχείου σωρού (Heap). Τα αρχεία ευρετηρίου ονομάζονται αυτόματα `<relation>-<domain>.isam`.
- `-d <0..4>`: Πεδίο δεικτοδότησης / αναζήτησης:
  - `0`: `id` (`int`)
  - `1`: `firstname` (`char[25]`)
  - `2`: `lastname` (`char[20]`)
  - `3`: `postcode` (`int`)
  - `4`: `city` (`char[20]`)
- `-x <index.isam>`: Αρχείο ευρετηρίου ISAM για αναζήτηση.
- `-o <1..3>`: Τελεστής σύγκρισης:
  - `1`: `EQUAL` (`=`)
  - `2`: `LESS_THAN` (`<`)
  - `3`: `GREATER_THAN` (`>`)
- `-v <value>`: Τιμή αναζήτησης.
- `-y`: Εκτύπωση μόνο του πλήθους των εγγραφών που ταιριάζουν.

### Παραδείγματα Χρήσης

1. **Δημιουργία αρχείου Heap και ευρετηρίου ISAM από αρχείο εισόδου:**
   ```bash
   ./bin/myisam -i inputs/records.txt -r DBs/customers -d 0
   ```

2. **Δημιουργία επιπλέον ευρετηρίου ISAM πάνω σε υπάρχον αρχείο Heap:**
   ```bash
   ./bin/myisam -r DBs/customers -d 4
   ```

3. **Αναζήτηση μέσω ευρετηρίου ISAM:**
   ```bash
   ./bin/myisam -r DBs/customers -x DBs/customers-city.isam -o 1 -v Athina
   ./bin/myisam -r DBs/customers -x DBs/customers-id.isam -o 2 -v 250 -y
   ```

4. **Σειριακή αναζήτηση στο αρχείο Heap (χωρίς ευρετήριο):**
   ```bash
   ./bin/myisam -r DBs/customers -d 4 -o 1 -v Athina -y
   ```