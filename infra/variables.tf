variable "github_owner" {
  description = "GitHub user or org that owns the repo. Also scopes the github provider."
  type        = string
}

variable "github_repository" {
  description = "Repository name, without the owner prefix."
  type        = string
}
