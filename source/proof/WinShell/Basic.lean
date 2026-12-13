/-
  Shared facts about the matcher used by the refinement proofs.
-/
namespace WinShell

/-- `dropStars` removes a run of leading `*` characters. -/
def dropStars : List Char → List Char
  | [] => []
  | c :: p => if c = '*' then dropStars p else c :: p

@[simp] theorem dropStars_nil : dropStars [] = [] := rfl

@[simp] theorem dropStars_star (p : List Char) : dropStars ('*' :: p) = dropStars p := by
  simp [dropStars]

theorem dropStars_eq_self (p : List Char) (h : ∀ c, c ∈ p → c ≠ '*') :
    dropStars p = p := by
  induction p with
  | nil => rfl
  | cons c p _ih =>
      have hc : c ≠ '*' := h c (by simp)
      simp [dropStars, hc]

end WinShell
