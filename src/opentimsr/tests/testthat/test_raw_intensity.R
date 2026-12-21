library(opentimsr)

setup_opensource()
path.d <- system.file("extdata", "test.d", package = "opentimsr")
D <- OpenTIMS(path.d)

test_that("raw_intensity is not among the default columns", {
  expect_false("raw_intensity" %in% names(query(D, 1)))
})

test_that("raw_intensity equals intensity at a 100 ms accumulation time", {
  X <- query(D, c(1, 2), columns = c("intensity", "raw_intensity"))
  expect_identical(X$raw_intensity, X$intensity)
})

# test.d with AccumulationTime 40 ms in frame 1 and 137.5 ms in frame 2.
varied.d <- file.path(tempfile(), "varied.d")
dir.create(varied.d, recursive = TRUE)
file.copy(file.path(path.d, c("analysis.tdf", "analysis.tdf_bin")), varied.d)
sql_conn <- DBI::dbConnect(RSQLite::SQLite(), file.path(varied.d, "analysis.tdf"))
DBI::dbExecute(sql_conn, "UPDATE Frames SET AccumulationTime = 40 WHERE Id = 1")
DBI::dbExecute(sql_conn, "UPDATE Frames SET AccumulationTime = 137.5 WHERE Id = 2")
DBI::dbDisconnect(sql_conn)
V <- OpenTIMS(varied.d)

test_that("intensity is raw_intensity corrected to 100 ms", {
  for (f in 1:2) {
    acc <- c(40, 137.5)[f]
    X <- query(V, f, columns = c("intensity", "raw_intensity"))
    expect_false(identical(X$raw_intensity, X$intensity))
    expect_identical(X$intensity, as.integer(floor(X$raw_intensity * (100 / acc) + 0.5)))
  }
})

test_that("raw_intensity alone, by slice and per frame agree with query", {
  both <- query(V, c(1, 2), columns = c("frame", "raw_intensity"))
  expect_identical(names(query(V, c(1, 2), columns = "raw_intensity")), "raw_intensity")
  expect_identical(query(V, c(1, 2), columns = "raw_intensity")$raw_intensity, both$raw_intensity)
  expect_identical(query_slice(V, 1, 2, columns = "raw_intensity")$raw_intensity, both$raw_intensity)
  sep <- get_separate_frames(V, c(2, 1), columns = c("raw_intensity", "intensity"))
  for (f in c("1", "2"))
    expect_identical(sep[[f]], query(V, as.integer(f), c("raw_intensity", "intensity")))
})

test_that("the default columns do not change when raw_intensity is asked for too", {
  plain <- query(V, c(1, 2))
  with_raw <- query(V, c(1, 2), columns = c(opentimsr:::all_columns, "raw_intensity"))
  expect_identical(with_raw[, opentimsr:::all_columns], plain)
})

test_that("unknown columns are still rejected", {
  expect_error(query(V, 1, "raw"), "Wrong column names")
  expect_error(query_slice(V, 1, 2, columns = "raw"), "Wrong column names")
})

CloseTIMS(V)
CloseTIMS(D)
