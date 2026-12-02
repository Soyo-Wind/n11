((lambda (rev length iota sieve merge-sort sum)
   ((lambda (primes)
      ((lambda (sorted)
         (cons (cons 'count (length sorted 0))
               (cons (cons 'sum (sum sorted 0))
                     (cons 'primes sorted))))
       (merge-sort (rev primes nil))))
    (sieve (iota 2 200 nil) nil)))

 (label rev
   (lambda (lst acc)
     (if (eq lst nil) acc (rev (cdr lst) (cons (car lst) acc)))))

 (label length
   (lambda (lst acc)
     (if (eq lst nil) acc (length (cdr lst) (+ acc 1)))))

 (label iota
   (lambda (cur end acc)
     (if (eq cur (+ end 1))
         ((label r (lambda (l a) (if (eq l nil) a (r (cdr l) (cons (car l) a))))) acc nil)
         (iota (+ cur 1) end (cons cur acc)))))

 (label sieve
   (lambda (nums primes)
     (if (eq nums nil)
         ((label r (lambda (l a) (if (eq l nil) a (r (cdr l) (cons (car l) a))))) primes nil)
         ((lambda (p rest)
            (sieve
             ((label drop-multiples
                (lambda (l cur-p acc)
                  (if (eq l nil)
                      ((label r (lambda (x a) (if (eq x nil) a (r (cdr x) (cons (car x) a))))) acc nil)
                      (if (eq (car l) cur-p)
                          (drop-multiples (cdr l) (+ cur-p p) acc)
                          (if ((label gt (lambda (a b) (if (eq a 0) nil (if (eq b 0) t (gt (- a 1) (- b 1)))))) (car l) cur-p)
                              (drop-multiples l (+ cur-p p) acc)
                              (drop-multiples (cdr l) cur-p (cons (car l) acc)))))))
              rest (+ p p) nil)
             (cons p primes)))
          (car nums) (cdr nums)))))

 (label merge-sort
   (lambda (lst)
     (if (eq lst nil)
         nil
         (if (eq (cdr lst) nil)
             lst
             ((lambda (halves)
                ((label merge
                   (lambda (a b acc)
                     (if (eq a nil)
                         ((label r-app (lambda (x y) (if (eq x nil) y (r-app (cdr x) (cons (car x) y))))) acc b)
                         (if (eq b nil)
                             ((label r-app (lambda (x y) (if (eq x nil) y (r-app (cdr x) (cons (car x) y))))) acc a)
                             (if ((label leq (lambda (x y) (if (eq x 0) t (if (eq y 0) nil (leq (- x 1) (- y 1)))))) (car a) (car b))
                                 (merge (cdr a) b (cons (car a) acc))
                                 (merge a (cdr b) (cons (car b) acc)))))))
                 (merge-sort (car halves))
                 (merge-sort (cdr halves))
                 nil))
              ((label split
                 (lambda (l left right toggle)
                   (if (eq l nil)
                       (cons left right)
                       (if (eq toggle 0)
                           (split (cdr l) (cons (car l) left) right 1)
                           (split (cdr l) left (cons (car l) right) 0)))))
               lst nil nil 0))))))

 (label sum
   (lambda (lst acc)
     (if (eq lst nil) acc (sum (cdr lst) (+ acc (car lst)))))))
