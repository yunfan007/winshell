/-
  A model of the parts of WinShell's memory management that are easy to get
  wrong: reference counting, weak references, and the mark-sweep cycle
  collector.

  The model is deliberately abstract.  It does not model the Windows heap,
  `CRITICAL_SECTION`, the tombstone table, or pointer addresses.  What it does
  model is the graph shape that ARC operates on: objects have a strong count
  and a list of outgoing edges, a weak reference names a target, and the cycle
  collector keeps exactly the objects reachable from an external root set.

  The important theorems are:

  * `retain_strong` / `retain_zero` / `release_zero` / `release_one`:
    retain increments only a positive count, a zero count cannot be
    resurrected, and the last release removes the object;
  * `release_retain` and `release_strong_le`: retain/release pair back to the
    original graph, and release never increases a count;
  * `weak_lock_some_strong_pos` and `weak_lock_none_after_release_one`:
    a weak lock only returns a live object with a positive count, and the last
    strong release makes every weak lock fail;
  * `sweep_some_iff_reachable` and `sweep_wellFormed`: collection keeps
    exactly the reachable objects and leaves no edge to a freed object;
  * `collect_preserves_external`: an object whose strong count exceeds its
    internal in-degree is an external root and survives collection;
  * `collect_no_dangling`: every edge that survives a collection points at an
    object that also survives.

  The model boundary is written in the manual: it does not prove the C
  implementation's pointer arithmetic or concurrency, only the ownership
  invariants that the C implementation is supposed to maintain. -/
namespace WinShell.Memory

/-- A heap object as seen by the collector: a strong count and outgoing edges.
`none` in a `Graph` means the object has already been freed. -/
structure Obj where
  strong : Nat
  edges : List Nat
  deriving Repr, DecidableEq

/-- A heap is a partial map from object ids to objects. -/
abbrev Graph := Nat → Option Obj

/-- Every edge points at an object that currently exists.  This is the
well-formedness condition the collector requires before it starts. -/
def WellFormed (g : Graph) : Prop :=
  ∀ a o b, g a = some o → b ∈ o.edges → ∃ o', g b = some o'

/-- The external root set supplied by the caller.  ARC computes it as
"strong count greater than the number of incoming edges"; the collector proof
only needs the predicate, not the arithmetic that produces it. -/
def RootsLive (roots : Nat → Prop) (g : Graph) : Prop :=
  ∀ a, roots a → ∃ o, g a = some o

/-- Reachability from the external roots, following object edges. -/
inductive Reachable (roots : Nat → Prop) (g : Graph) : Nat → Prop
  | root {a o} (hr : roots a) (hg : g a = some o) : Reachable roots g a
  | step {a b o} (ha : Reachable roots g a) (hg : g a = some o)
      (hb : b ∈ o.edges) : Reachable roots g b

/-- A reachable id always names a live object, assuming the graph is
well-formed. -/
theorem reachable_is_live {roots g a} (hwf : WellFormed g)
    (h : Reachable roots g a) : ∃ o, g a = some o := by
  induction h with
  | root hr hg => exact ⟨_, hg⟩
  | step ha hg hb ih => exact hwf _ _ _ hg hb

/-- Mark-sweep collection: keep reachable objects and drop every edge that
points outside the reachable set.  The original graph is not mutated; the
result is a new graph. -/
noncomputable def sweep (g : Graph) (roots : Nat → Prop) : Graph := by
  classical
  exact fun a =>
    match g a with
    | none => none
    | some o =>
        if _h : Reachable roots g a then
          some { o with edges := o.edges.filter (fun b => decide (Reachable roots g b)) }
        else none

/-- An unreachable object is removed by the sweep. -/
theorem sweep_none_of_not_reachable {g roots a}
    (hr : ¬ Reachable roots g a) : sweep g roots a = none := by
  cases hg : g a with
  | none => simp [sweep, hg]
  | some o => simp [sweep, hg, hr]

/-- A reachable object survives the sweep. -/
theorem sweep_some_of_reachable {g roots a} (hwf : WellFormed g)
    (hr : Reachable roots g a) : ∃ o, sweep g roots a = some o := by
  classical
  rcases reachable_is_live hwf hr with ⟨o, hg⟩
  exact ⟨{ o with edges := o.edges.filter (fun b => decide (Reachable roots g b)) },
    by simp [sweep, hg, hr]⟩

/-- Conversely, anything that survives the sweep was reachable. -/
theorem reachable_of_sweep_some {g roots a o}
    (h : sweep g roots a = some o) : Reachable roots g a := by
  by_cases hr : Reachable roots g a
  · exact hr
  · have hnone : sweep g roots a = none := sweep_none_of_not_reachable hr
    rw [hnone] at h
    contradiction

/-- Every edge in the swept graph points at a reachable id. -/
theorem sweep_edge_reachable {g roots a o b}
    (ha : sweep g roots a = some o) (hb : b ∈ o.edges) :
    Reachable roots g b := by
  classical
  have hr : Reachable roots g a := reachable_of_sweep_some ha
  cases hg : g a with
  | none =>
      simp [sweep, hg] at ha
  | some o0 =>
      have hsome : sweep g roots a =
          some { o0 with
            edges := o0.edges.filter (fun b => decide (Reachable roots g b)) } := by
        simp [sweep, hg, hr]
      rw [hsome] at ha
      injection ha with hEq
      rw [← hEq] at hb
      have hb' : b ∈ o0.edges ∧ Reachable roots g b := by
        simpa using (List.mem_filter.mp hb)
      exact hb'.2

/-- A surviving edge has a surviving target, so the collector cannot leave a
dangling pointer behind. -/
theorem collect_no_dangling {g roots a o b} (hwf : WellFormed g)
    (ha : sweep g roots a = some o) (hb : b ∈ o.edges) :
    ∃ o', sweep g roots b = some o' := by
  exact sweep_some_of_reachable hwf (sweep_edge_reachable ha hb)

/-- Every external root survives collection. -/
theorem collect_preserves_root {g roots a} (hwf : WellFormed g)
    (hroots : RootsLive roots g) (hr : roots a) :
    ∃ o, sweep g roots a = some o := by
  rcases hroots a hr with ⟨o, hg⟩
  exact sweep_some_of_reachable hwf (Reachable.root hr hg)

/-- Every reachable object survives collection. -/
theorem collect_preserves_reachable {g roots a} (hwf : WellFormed g)
    (hr : Reachable roots g a) : ∃ o, sweep g roots a = some o :=
  sweep_some_of_reachable hwf hr

/-- Every unreachable object is removed by collection. -/
theorem collect_removes_unreachable {g roots a}
    (hr : ¬ Reachable roots g a) : sweep g roots a = none :=
  sweep_none_of_not_reachable hr

/-- A slot survives collection exactly when it was reachable. -/
theorem sweep_some_iff_reachable {g roots a} (hwf : WellFormed g) :
    (∃ o, sweep g roots a = some o) ↔ Reachable roots g a := by
  constructor
  · rintro ⟨o, ho⟩
    exact reachable_of_sweep_some ho
  · intro hr
    exact sweep_some_of_reachable hwf hr

/-- A slot is removed exactly when it was unreachable. -/
theorem sweep_none_iff_not_reachable {g roots a} (hwf : WellFormed g) :
    sweep g roots a = none ↔ ¬ Reachable roots g a := by
  constructor
  · intro h hr
    rcases sweep_some_of_reachable hwf hr with ⟨o, ho⟩
    rw [h] at ho
    contradiction
  · exact sweep_none_of_not_reachable

/-- Every edge that survives the sweep already existed in the original graph. -/
theorem sweep_edge_mem_original {g roots a o b}
    (ha : sweep g roots a = some o) (hb : b ∈ o.edges) :
    ∃ o0, g a = some o0 ∧ b ∈ o0.edges := by
  classical
  have hr : Reachable roots g a := reachable_of_sweep_some ha
  cases hg : g a with
  | none => simp [sweep, hg] at ha
  | some o0 =>
      have hsome : sweep g roots a =
          some { o0 with
            edges := o0.edges.filter (fun b => decide (Reachable roots g b)) } := by
        simp [sweep, hg, hr]
      rw [hsome] at ha
      injection ha with hEq
      rw [← hEq] at hb
      exact ⟨o0, rfl, (List.mem_filter.mp hb).1⟩

/-- The swept graph is well-formed: no surviving edge points at a freed
object. -/
theorem sweep_wellFormed {g roots} (hwf : WellFormed g) :
    WellFormed (sweep g roots) := by
  intro a o b ha hb
  exact collect_no_dangling hwf ha hb

/- ------------------------------------------------------- external roots -/

/-- Number of edges from the listed live objects into `b`.  The C collector
computes the same quantity in `gc_refs`, but stores it in the object header;
the proof keeps it as a pure function so the root rule is explicit. -/
noncomputable def incoming (ids : List Nat) (g : Graph) (b : Nat) : Nat :=
  (ids.filter fun a =>
    match g a with
    | none => false
    | some o => decide (b ∈ o.edges)).length

/-- The collector's external-root predicate: the strong count exceeds the
number of references coming from other live objects.  A slot that is absent is
never a root. -/
def External (ids : List Nat) (g : Graph) (a : Nat) : Prop :=
  match g a with
  | none => False
  | some o => incoming ids g a < o.strong

/-- An external root is necessarily a live object. -/
theorem external_live {ids : List Nat} {g : Graph} {a : Nat}
    (h : External ids g a) : ∃ o, g a = some o := by
  cases hg : g a with
  | none => simp [External, hg] at h
  | some o =>
      exact ⟨o, rfl⟩

/-- The `External` predicate satisfies the collector's `RootsLive` side
condition, so all generic sweep theorems apply to it. -/
theorem external_roots_live (ids : List Nat) (g : Graph) :
    RootsLive (External ids g) g := by
  intro a h
  exact external_live h

/-- An object with a positive count and no incoming internal edge is treated
as an external root.  This is the case of a freshly created object, whose only
reference is the handle held by the caller. -/
theorem external_of_zero_incoming {ids : List Nat} {g : Graph} {a : Nat}
    {o : Obj} (hg : g a = some o) (h0 : incoming ids g a = 0)
    (hpos : 0 < o.strong) : External ids g a := by
  simp [External, hg, h0, hpos]

/-- Collection preserves every object that has an outside reference.  This is
the central safety property of the trial-deletion collector: an object whose
strong count exceeds its internal in-degree is never reclaimed. -/
theorem collect_preserves_external {ids : List Nat} {g : Graph} {a : Nat}
    (hwf : WellFormed g) (h : External ids g a) :
    ∃ o, sweep g (External ids g) a = some o := by
  exact collect_preserves_root hwf (external_roots_live ids g) h

/- ---------------------------------------------------------------- counter -/

/-- Overwrite one slot. -/
def put (g : Graph) (a : Nat) (o : Obj) : Graph :=
  fun x => if x = a then some o else g x

/-- Remove one slot. -/
def erase (g : Graph) (a : Nat) : Graph :=
  fun x => if x = a then none else g x

/-- A retain operation on a live, positively-counted object increments its
strong count.  A zero count is already in the "dying" state in the C runtime,
so retain is a no-op there rather than resurrecting the object. -/
def retain (g : Graph) (a : Nat) : Graph :=
  match g a with
  | none => g
  | some o => if o.strong = 0 then g else put g a { o with strong := o.strong + 1 }

/-- A release operation decrements a positive count; the last release removes
the object.  Releasing a zero-count or dead slot is a no-op, which mirrors the
C runtime's "bad release is ignored, never negative" rule. -/
def release (g : Graph) (a : Nat) : Graph :=
  match g a with
  | none => g
  | some o =>
      if o.strong = 0 then g
      else if o.strong = 1 then erase g a
      else put g a { o with strong := o.strong - 1 }

/-- Retain leaves a live object live and increments exactly once. -/
theorem retain_strong {g : Graph} {a : Nat} {o : Obj} (hg : g a = some o)
    (hpos : 0 < o.strong) :
    ∃ o', retain g a a = some o' ∧ o'.strong = o.strong + 1 := by
  refine ⟨{ o with strong := o.strong + 1 }, ?_, rfl⟩
  have h0 : o.strong ≠ 0 := by omega
  simp [retain, hg, h0, put]

/-- Retain on a zero-count object is a no-op: it cannot resurrect an object
that is already on the destruction path. -/
theorem retain_zero {g : Graph} {a : Nat} {o : Obj} (hg : g a = some o)
    (h0 : o.strong = 0) : retain g a = g := by
  simp [retain, hg, h0]

/-- Retain on a dead slot is a no-op. -/
theorem retain_dead {g : Graph} {a : Nat} (hg : g a = none) : retain g a = g := by
  simp [retain, hg]

/-- Release of a zero count is a no-op. -/
theorem release_zero {g : Graph} {a : Nat} {o : Obj} (hg : g a = some o)
    (h0 : o.strong = 0) : release g a = g := by
  simp [release, hg, h0]

/-- Release of the last strong reference removes the slot. -/
theorem release_one {g : Graph} {a : Nat} {o : Obj} (hg : g a = some o)
    (h1 : o.strong = 1) : release g a a = none := by
  simp [release, hg, h1, erase]

/-- Release of a count greater than one leaves a smaller positive count. -/
theorem release_many {g : Graph} {a : Nat} {o : Obj} (hg : g a = some o)
    (h : 1 < o.strong) :
    ∃ o', release g a a = some o' ∧ o'.strong = o.strong - 1 := by
  refine ⟨{ o with strong := o.strong - 1 }, ?_, rfl⟩
  have h0 : o.strong ≠ 0 := by omega
  have h1 : o.strong ≠ 1 := by omega
  simp [release, hg, h0, h1, put]

/-- Release never increases a strong count.  In particular, a release on a
zero-count object leaves the count at zero; the C implementation restores the
counter after observing a negative value, which this Nat-valued model makes
impossible by construction. -/
theorem release_strong_le {g : Graph} {a : Nat} {o o' : Obj}
    (hg : g a = some o) (h : release g a a = some o') : o'.strong ≤ o.strong := by
  by_cases h0 : o.strong = 0
  · have hrel : release g a = g := by simp [release, hg, h0]
    rw [hrel] at h
    simp [hg] at h
    subst h
    omega
  · by_cases h1 : o.strong = 1
    · simp [release, hg, h1, erase] at h
    · simp [release, hg, h0, h1, put] at h
      have hEq : o' = { o with strong := o.strong - 1 } := by
        simpa using h.symm
      rw [hEq]
      simp

/-- Retain followed by release is the identity, provided the original count is
positive.  This is the retain/release pairing that all callers rely on. -/
theorem release_retain {g : Graph} {a : Nat} {o : Obj} (hg : g a = some o)
    (hpos : 0 < o.strong) : release (retain g a) a = g := by
  funext x
  by_cases hx : x = a
  · subst hx
    have h0 : o.strong ≠ 0 := by omega
    simp [retain, release, hg, h0, put]
  · have h0 : o.strong ≠ 0 := by omega
    simp [retain, release, hg, h0, put, hx]

/-- Retain does not change the outgoing edges of the target. -/
theorem retain_edges {g : Graph} {a : Nat} {o : Obj} (hg : g a = some o)
    (hpos : 0 < o.strong) :
    ∃ o', retain g a a = some o' ∧ o'.edges = o.edges := by
  refine ⟨{ o with strong := o.strong + 1 }, ?_, rfl⟩
  have h0 : o.strong ≠ 0 := by omega
  simp [retain, hg, h0, put]

/- ------------------------------------------------------------- weak refs -/

/-- A weak reference: target id plus an alive flag.  The C implementation also
keeps a linked list of all weak references for unlinking; that bookkeeping is
not needed to prove the safety property. -/
structure Weak where
  target : Nat
  alive : Bool
  deriving Repr, DecidableEq

/-- Locking a weak reference either yields a live, positively-counted target
or `none`.  The C runtime checks both `magic == LIVE` and `strong > 0`; the
latter is what prevents a weak lock from resurrecting a zero-count object. -/
def weakLock (g : Graph) (w : Weak) : Option Nat :=
  if w.alive then
    match g w.target with
    | none => none
    | some o => if 0 < o.strong then some w.target else none
  else none

/-- A successful weak lock names a live object: it cannot hand out a stale
pointer. -/
theorem weak_lock_some_live {g : Graph} {w : Weak} {a : Nat}
    (h : weakLock g w = some a) : ∃ o, g a = some o := by
  unfold weakLock at h
  by_cases ha : w.alive
  · simp only [ha, ite_true] at h
    cases hg : g w.target with
    | none => simp [hg] at h
    | some o =>
        by_cases hpos : 0 < o.strong
        · simp [hg, hpos] at h
          rw [← h]
          exact ⟨o, hg⟩
        · simp [hg, hpos] at h
  · simp [ha] at h

/-- A successful weak lock additionally guarantees a positive count, so the
returned handle can be retained and released normally. -/
theorem weak_lock_some_strong_pos {g : Graph} {w : Weak} {a : Nat}
    (h : weakLock g w = some a) : ∃ o, g a = some o ∧ 0 < o.strong := by
  unfold weakLock at h
  by_cases ha : w.alive
  · simp only [ha, ite_true] at h
    cases hg : g w.target with
    | none => simp [hg] at h
    | some o =>
        by_cases hpos : 0 < o.strong
        · simp [hg, hpos] at h
          rw [← h]
          exact ⟨o, hg, hpos⟩
        · simp [hg, hpos] at h
  · simp [ha] at h

/-- A zero-count target cannot be locked through a weak reference. -/
theorem weak_lock_none_of_zero {g : Graph} {w : Weak} {o : Obj}
    (hg : g w.target = some o) (h0 : o.strong = 0) : weakLock g w = none := by
  by_cases ha : w.alive <;> simp [weakLock, ha, hg, h0]

/-- Erasing the target makes every future weak lock fail. -/
theorem weak_lock_none_after_erase (g : Graph) (w : Weak) :
    weakLock (erase g w.target) w = none := by
  by_cases ha : w.alive <;> simp [weakLock, erase, ha]

/-- The last strong release erases the target, so a weak reference that named
it cannot be locked afterwards. -/
theorem release_one_eq_erase {g : Graph} {a : Nat} {o : Obj} (hg : g a = some o)
    (h1 : o.strong = 1) : release g a = erase g a := by
  funext x
  by_cases hx : x = a
  · subst hx
    simp [release, hg, h1, erase]
  · simp [release, hg, h1, erase, hx]

/-- The last strong release erases the target, so a weak reference that named
it cannot be locked afterwards. -/
theorem weak_lock_none_after_release_one {g : Graph} {a : Nat} {o : Obj}
    {w : Weak} (hg : g a = some o) (h1 : o.strong = 1) (ht : w.target = a) :
    weakLock (release g a) w = none := by
  subst ht
  rw [release_one_eq_erase hg h1]
  exact weak_lock_none_after_erase g w

/-- Marking a weak reference dead makes every future lock fail. -/
def detachWeak (w : Weak) : Weak :=
  { w with target := 0, alive := false }

/-- After detach, a weak lock can never return the old target. -/
theorem detach_weak_lock_none (g : Graph) (w : Weak) :
    weakLock g (detachWeak w) = none := by
  simp [detachWeak, weakLock]

end WinShell.Memory
