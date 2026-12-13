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

  * `retain_strong` / `release_zero` / `release_one`: retain increments,
    release never turns a count negative, and releasing the last strong
    reference removes the object;
  * `weak_lock_some_live` and `detach_weak_lock_none`: a weak lock never
    returns a dead target;
  * `collect_preserves_root` and `collect_preserves_reachable`: the collector
    never frees an externally rooted or reachable object;
  * `collect_no_dangling`: every edge that survives a collection points at an
    object that also survives.

  The model boundary is written in the manual: it does not prove the C
  implementation's pointer arithmetic or concurrency, only the ownership
  invariants that the C implementation is supposed to maintain.
-/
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

/- ---------------------------------------------------------------- counter -/

/-- Overwrite one slot. -/
def put (g : Graph) (a : Nat) (o : Obj) : Graph :=
  fun x => if x = a then some o else g x

/-- Remove one slot. -/
def erase (g : Graph) (a : Nat) : Graph :=
  fun x => if x = a then none else g x

/-- A retain operation on a live object increments its strong count. -/
def retain (g : Graph) (a : Nat) : Graph :=
  match g a with
  | none => g
  | some o => put g a { o with strong := o.strong + 1 }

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
theorem retain_strong {g : Graph} {a : Nat} {o : Obj} (hg : g a = some o) :
    ∃ o', retain g a a = some o' ∧ o'.strong = o.strong + 1 := by
  refine ⟨{ o with strong := o.strong + 1 }, ?_, rfl⟩
  simp [retain, hg, put]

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

/- ------------------------------------------------------------- weak refs -/

/-- A weak reference: target id plus an alive flag.  The C implementation also
keeps a linked list of all weak references for unlinking; that bookkeeping is
not needed to prove the safety property. -/
structure Weak where
  target : Nat
  alive : Bool
  deriving Repr, DecidableEq

/-- Locking a weak reference either yields a live target or `none`. -/
def weakLock (g : Graph) (w : Weak) : Option Nat :=
  if w.alive then
    match g w.target with
    | none => none
    | some _ => some w.target
  else none

/-- A successful weak lock names a live object: it cannot hand out a stale
pointer. -/
theorem weak_lock_some_live {g : Graph} {w : Weak} {a : Nat}
    (h : weakLock g w = some a) : ∃ o, g a = some o := by
  unfold weakLock at h
  by_cases ha : w.alive
  · simp [ha] at h
    cases hg : g w.target with
    | none => simp [hg] at h
    | some o =>
        simp [hg] at h
        rw [← h]
        exact ⟨o, hg⟩
  · simp [ha] at h

/-- Marking a weak reference dead makes every future lock fail. -/
def detachWeak (w : Weak) : Weak :=
  { w with target := 0, alive := false }

/-- After detach, a weak lock can never return the old target. -/
theorem detach_weak_lock_none (g : Graph) (w : Weak) :
    weakLock g (detachWeak w) = none := by
  simp [detachWeak, weakLock]

end WinShell.Memory
