terraform {
  required_version = ">= 1.10"

  required_providers {
    github = {
      source  = "integrations/github"
      version = "~> 6.0"
    }
  }

  # State is local (infra/terraform.tfstate, gitignored). It only tracks this
  # one repo, so if it is ever lost, re-adopt the repo with:
  #   terraform import github_repository.this grabkvm
}

# Authenticates from the GITHUB_TOKEN environment variable (the flake's infra
# shell exports it from `gh auth token`). Needs the `repo` scope.
provider "github" {
  owner = var.github_owner
}
