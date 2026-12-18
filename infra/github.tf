#
# The GitHub repo for grabkvm. Imported as it was when Terraform took over:
# settings here match GitHub, so the import changed nothing.
#

resource "github_repository" "this" {
  name       = var.github_repository
  visibility = "private"

  has_issues      = true
  has_projects    = true
  has_wiki        = true
  has_discussions = false

  # Terraform owning a repository means `terraform destroy` would DELETE it,
  # history and all. prevent_destroy refuses to plan the deletion at all;
  # archive_on_destroy downgrades a forced destroy to an archive.
  archive_on_destroy = true

  lifecycle {
    prevent_destroy = true
  }
}
