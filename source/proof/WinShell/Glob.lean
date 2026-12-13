/-
  A model of the glob matcher in `src/core/pat.c`.

  The model covers the two metacharacters that carry the recursion:
  `*` (any sequence) and `?` (exactly one character).  Character classes and
  backslash escapes are parsed by the C code but are not part of this model;
  theorems below therefore quantify over patterns that do not contain them.
-/
namespace WinShell.Glob

/-- `patMatch p s` is the boolean matcher.  `*` may consume zero or more
characters and backtracking is expressed by the two recursive calls. -/
def patMatch : List Char → List Char → Bool
  | [], s => s.isEmpty
  | '*' :: p, s =>
      patMatch p s || (match s with
        | [] => false
        | _ :: s' => patMatch ('*' :: p) s')
  | '?' :: p, s =>
      match s with
      | [] => false
      | _ :: s' => patMatch p s'
  | c :: p, s =>
      match s with
      | [] => false
      | d :: s' => (c == d) && patMatch p s'
termination_by p s => (p.length, s.length)

@[simp] theorem patMatch_nil (s : List Char) : patMatch [] s = s.isEmpty := by
  simp [patMatch]

@[simp] theorem patMatch_star_nil (p : List Char) : patMatch ('*' :: p) [] = patMatch p [] := by
  simp [patMatch]

@[simp] theorem patMatch_star_cons (p : List Char) (c : Char) (s : List Char) :
    patMatch ('*' :: p) (c :: s) = (patMatch p (c :: s) || patMatch ('*' :: p) s) := by
  rw [patMatch]

@[simp] theorem patMatch_quest_nil (p : List Char) : patMatch ('?' :: p) [] = false := by
  simp [patMatch]

@[simp] theorem patMatch_quest_cons (p : List Char) (c : Char) (s : List Char) :
    patMatch ('?' :: p) (c :: s) = patMatch p s := by
  simp [patMatch]

/-- A `*` matches exactly when the remaining pattern matches some suffix. -/
theorem patMatch_star_iff (p s : List Char) :
    patMatch ('*' :: p) s = true ↔ ∃ t u, s = t ++ u ∧ patMatch p u = true := by
  induction s generalizing p with
  | nil =>
      constructor
      · intro h
        exact ⟨[], [], rfl, by simpa using h⟩
      · rintro ⟨t, u, h, hm⟩
        cases t with
        | nil =>
            change [] = u at h
            rw [← h] at hm
            rw [patMatch_star_nil]
            exact hm
        | cons _ _ => simp at h
  | cons c cs ih =>
      constructor
      · intro h
        rw [patMatch_star_cons, Bool.or_eq_true] at h
        rcases h with h | h
        · exact ⟨[], c :: cs, rfl, h⟩
        · rcases (ih p).mp h with ⟨t, u, ht, hu⟩
          exact ⟨c :: t, u, by simp [ht], hu⟩
      · rintro ⟨t, u, ht, hu⟩
        rw [patMatch_star_cons, Bool.or_eq_true]
        cases t with
        | nil =>
            change c :: cs = u at ht
            rw [← ht] at hu
            exact Or.inl hu
        | cons x xs =>
            simp at ht
            obtain ⟨-, ht⟩ := ht
            exact Or.inr ((ih p).mpr ⟨xs, u, ht, hu⟩)

/-- A pattern containing neither `*` nor `?` matches exactly itself. -/
theorem patMatch_literal (p s : List Char)
    (hstar : ∀ c, c ∈ p → c ≠ '*') (hquest : ∀ c, c ∈ p → c ≠ '?') :
    patMatch p s = decide (p = s) := by
  induction p generalizing s with
  | nil =>
      cases s <;> simp
  | cons c p ih =>
      have hc_star : c ≠ '*' := hstar c (by simp)
      have hc_quest : c ≠ '?' := hquest c (by simp)
      have ih' : ∀ d, d ∈ p → d ≠ '*' := fun d hd => hstar d (by simp [hd])
      have ih'' : ∀ d, d ∈ p → d ≠ '?' := fun d hd => hquest d (by simp [hd])
      cases s with
      | nil =>
          by_cases h1 : c = '*' <;> by_cases h2 : c = '?' <;> simp_all [patMatch]
      | cons d s =>
          by_cases hcd : c = d
          · subst hcd
            by_cases h1 : c = '*' <;> by_cases h2 : c = '?' <;>
              simp_all [patMatch, ih s ih' ih'']
          · by_cases h1 : c = '*' <;> by_cases h2 : c = '?' <;>
              simp_all [patMatch, ih s ih' ih'']

end WinShell.Glob
