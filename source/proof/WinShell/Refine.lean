/-
  A refinement model of the `pmatch_n` loop in `src/core/pat.c`.

  `patMatchC` follows the C control flow: `*` tries the rest of the pattern at
  position 0, 1, ... of the subject (the `for (k = si;; k++)` loop), `?`
  consumes exactly one character and a literal consumes one character when it
  is equal.  Character classes and backslash escapes are outside this model.
-/
import WinShell.Basic
import WinShell.Glob

namespace WinShell.Refine

open WinShell Glob

/-- Apply `f` to every suffix of `s`, shortest last.  This is the bounded
`for (k = si;; k++)` loop of `pmatch_n` written as a fold. -/
def anySuffix (f : List Char → Bool) : List Char → Bool
  | [] => f []
  | c :: cs => f (c :: cs) || anySuffix f cs

/-- The loop of `pmatch_n`. -/
def patMatchC : List Char → List Char → Bool
  | [], s => s.isEmpty
  | '*' :: p, s => anySuffix (patMatchC p) s
  | '?' :: p, s =>
      match s with
      | [] => false
      | _ :: s' => patMatchC p s'
  | c :: p, s =>
      match s with
      | [] => false
      | d :: s' => (c == d) && patMatchC p s'

/-- The suffix scan succeeds iff the pattern matches some suffix. -/
theorem anySuffix_iff (f : List Char → Bool) (s : List Char) :
    anySuffix f s = true ↔ ∃ t u, s = t ++ u ∧ f u = true := by
  induction s with
  | nil =>
      constructor
      · intro h
        exact ⟨[], [], rfl, by simpa [anySuffix] using h⟩
      · rintro ⟨t, u, h, hu⟩
        cases t with
        | nil =>
            change [] = u at h
            rw [← h] at hu
            exact hu
        | cons _ _ => simp at h
  | cons c cs ih =>
      constructor
      · intro h
        simp only [anySuffix, Bool.or_eq_true] at h
        rcases h with h | h
        · exact ⟨[], c :: cs, rfl, h⟩
        · rcases ih.mp h with ⟨t, u, ht, hu⟩
          exact ⟨c :: t, u, by simp [ht], hu⟩
      · rintro ⟨t, u, ht, hu⟩
        simp only [anySuffix, Bool.or_eq_true]
        cases t with
        | nil =>
            left
            change c :: cs = u at ht
            rw [← ht] at hu
            exact hu
        | cons x xs =>
            right
            simp at ht
            obtain ⟨-, ht⟩ := ht
            exact ih.mpr ⟨xs, u, ht, hu⟩

/-- Two consecutive `*` are equivalent to one. -/
theorem patMatch_star_star (p s : List Char) :
    patMatch ('*' :: '*' :: p) s = patMatch ('*' :: p) s := by
  apply Bool.eq_iff_iff.mpr
  rw [patMatch_star_iff, patMatch_star_iff]
  constructor
  · rintro ⟨t, u, ht, hu⟩
    rcases (patMatch_star_iff p u).mp hu with ⟨t2, u2, hu2, h2⟩
    exact ⟨t ++ t2, u2, by rw [ht, hu2, List.append_assoc], h2⟩
  · rintro ⟨t, u, ht, hu⟩
    exact ⟨[], t ++ u, by simp [ht], (patMatch_star_iff p (t ++ u)).mpr ⟨t, u, rfl, hu⟩⟩

/-- Collapsing the leading stars of the rest of a pattern does not change the
meaning of a pattern that already starts with `*`. -/
theorem patMatch_star_dropStars (p s : List Char) :
    patMatch ('*' :: p) s = patMatch ('*' :: dropStars p) s := by
  induction p generalizing s with
  | nil => simp [dropStars]
  | cons c p ih =>
      by_cases hc : c = '*'
      · subst hc
        rw [patMatch_star_star]
        simp only [dropStars_star]
        exact ih s
      · simp [dropStars, hc]

/-- `patMatchC` agrees with the declarative matcher. -/
theorem patMatchC_eq_patMatch (p s : List Char) : patMatchC p s = patMatch p s := by
  induction p generalizing s with
  | nil => simp [patMatchC]
  | cons c p ih =>
      by_cases hc : c = '*'
      · subst hc
        apply Bool.eq_iff_iff.mpr
        simp only [patMatchC]
        rw [patMatch_star_iff, anySuffix_iff]
        constructor
        · rintro ⟨t, u, ht, hu⟩
          exact ⟨t, u, ht, by rw [← ih u]; exact hu⟩
        · rintro ⟨t, u, ht, hu⟩
          exact ⟨t, u, ht, by rw [ih u]; exact hu⟩
      · by_cases hq : c = '?'
        · subst hq
          apply Bool.eq_iff_iff.mpr
          cases s with
          | nil => simp [patMatchC]
          | cons d s =>
              simp only [patMatchC, patMatch_quest_cons]
              exact Bool.eq_iff_iff.mp (ih s)
        · apply Bool.eq_iff_iff.mpr
          cases s with
          | nil => simp [patMatchC, patMatch]
          | cons d s =>
              have hlit : patMatch (c :: p) (d :: s) = ((c == d) && patMatch p s) := by
                simp [patMatch]
              simp only [patMatchC, hlit, Bool.and_eq_true, beq_iff_eq]
              constructor
              · rintro ⟨rfl, h⟩
                exact ⟨rfl, (Bool.eq_iff_iff.mp (ih s)).mp h⟩
              · rintro ⟨rfl, h⟩
                exact ⟨rfl, (Bool.eq_iff_iff.mp (ih s)).mpr h⟩

end WinShell.Refine
